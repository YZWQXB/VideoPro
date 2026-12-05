#include "savevideofilethread.h"

#include <QMutexLocker>
#include <QDateTime>
#include <QElapsedTimer>
#include <QDebug>

#include <cstdlib>
#include <cstring>

namespace {

// 队列里的帧数上限: 编码跟不上采集时丢弃最旧的帧, 保证实时性
const int kMaxVideoQueueSize = 30;
const int kMaxAudioQueueSize = 50;

}

SaveVideoFileThread::SaveVideoFileThread(QObject *parent)
    : QThread(parent)
    , m_oc(nullptr)
    , m_fmt(nullptr)
    , m_videoCodec(nullptr)
    , m_audioCodec(nullptr)
    , m_haveVideo(false)
    , m_haveAudio(false)
    , m_lastVideoNode(nullptr)
    , m_isStop(false)
    , m_recording(false)
    , m_videoBeginFlag(true)
    , m_videoBeginTime(0)
    , m_videoPts(0)
    , m_audioPts(0)
    , m_frameCount(0)
    , m_audioFrameCount(0)
{
}

SaveVideoFileThread::~SaveVideoFileThread()
{
    slot_closeRecord();
    clearQueues();
}

bool SaveVideoFileThread::isRecording() const
{
    return m_recording;
}

// ==================== 1.1 做编码之前的准备 ====================
qint64 SaveVideoFileThread::msSinceLastWrite() const
{
    return m_lastWrite.isValid() ? m_lastWrite.elapsed() : 0;
}

void SaveVideoFileThread::slot_setInfo(const STRU_AV_FORMAT &format)
{
    if (m_recording || isRunning())
        return;

    // 新一轮推流：清掉上一轮可能残留的断流状态
    m_writeFailures = 0;
    m_streamDead = false;
    m_lastWrite.start();

    m_avFormat = format;

    m_video_st = OutputStream();
    m_audio_st = OutputStream();
    m_haveVideo = false;
    m_haveAudio = false;

    clearQueues();
    m_videoPts = 0;
    m_audioPts = 0;
    m_frameCount = 0;
    m_audioFrameCount = 0;
    m_videoBeginTime = 0;
    m_videoBeginFlag = true;

    {
        QMutexLocker locker(&m_mutex);
        m_isStop = false;
    }
    m_recording = true;

    // 编码在独立线程中完成, 不阻塞界面
    start();
}

// ==================== 2.1 视频队列 (PDF 7-3) ====================
void SaveVideoFileThread::videoDataQuene_Input(uint8_t *buffer, int size, int64_t time)
{
    BufferDataNode *node = static_cast<BufferDataNode *>(malloc(sizeof(BufferDataNode)));
    if (node == nullptr)
    {
        av_free(buffer);
        return;
    }
    node->buffer = buffer;
    node->bufferSize = size;
    node->time = time;

    QMutexLocker locker(&m_videoMutex);
    // 积压过多说明编码更不上, 丢掉最旧的帧
    while (m_videoDataList.size() >= kMaxVideoQueueSize)
    {
        BufferDataNode *old = m_videoDataList.takeFirst();
        av_free(old->buffer);
        free(old);
    }
    m_videoDataList.append(node);
}

BufferDataNode *SaveVideoFileThread::videoDataQuene_get(int64_t time)
{
    BufferDataNode *node = nullptr;

    QMutexLocker locker(&m_videoMutex);
    while (m_videoDataList.size() != 0)
    {
        node = m_videoDataList.takeFirst();
        if (m_videoDataList.size() == 0)
            break;

        // 淘汰掉早于"下一帧时间"的数据, 这些帧已经错过显示时机
        if (time > node->time)
        {
            av_free(node->buffer);
            node->buffer = nullptr;
            free(node);
            node = nullptr;
        }
        else
        {
            break;
        }
    }

    return node;
}

bool SaveVideoFileThread::videoQueueEmpty()
{
    QMutexLocker locker(&m_videoMutex);
    return m_videoDataList.isEmpty();
}

// ==================== 2.2 音频队列 (PDF 7-3) ====================
void SaveVideoFileThread::audioDataQuene_Input(uint8_t *buffer, int size)
{
    BufferDataNode *node = static_cast<BufferDataNode *>(malloc(sizeof(BufferDataNode)));
    if (node == nullptr)
    {
        free(buffer);
        return;
    }
    node->buffer = buffer;
    node->bufferSize = size;
    node->time = 0;

    QMutexLocker locker(&m_audioMutex);
    while (m_audioDataList.size() >= kMaxAudioQueueSize)
    {
        BufferDataNode *old = m_audioDataList.takeFirst();
        free(old->buffer);
        free(old);
    }
    m_audioDataList.append(node);
}

BufferDataNode *SaveVideoFileThread::audioDataQuene_get()
{
    QMutexLocker locker(&m_audioMutex);
    if (m_audioDataList.isEmpty())
        return nullptr;

    return m_audioDataList.takeFirst();
}

bool SaveVideoFileThread::audioQueueEmpty()
{
    QMutexLocker locker(&m_audioMutex);
    return m_audioDataList.isEmpty();
}

void SaveVideoFileThread::clearQueues()
{
    {
        QMutexLocker locker(&m_videoMutex);
        for (int i = 0; i < m_videoDataList.size(); ++i)
        {
            BufferDataNode *node = m_videoDataList.at(i);
            av_free(node->buffer);
            free(node);
        }
        m_videoDataList.clear();
    }

    // 稳帧缓存的上一帧也要回收
    if (m_lastVideoNode != nullptr)
    {
        av_free(m_lastVideoNode->buffer);
        free(m_lastVideoNode);
        m_lastVideoNode = nullptr;
    }

    {
        QMutexLocker locker(&m_audioMutex);
        for (int i = 0; i < m_audioDataList.size(); ++i)
        {
            BufferDataNode *node = m_audioDataList.at(i);
            free(node->buffer);
            free(node);
        }
        m_audioDataList.clear();
    }
}

// ==================== 3.1 采集数据的响应 ====================
void SaveVideoFileThread::slot_writeVideoFrame(uint8_t *picture_buf, int buffer_size)
{
    if (picture_buf == nullptr)
        return;

    if (!m_recording || m_isStop || buffer_size <= 0)
    {
        av_free(picture_buf);
        return;
    }

    // 记录第一帧的时间作为时间轴原点
    if (m_videoBeginFlag)
    {
        m_videoBeginTime = QDateTime::currentMSecsSinceEpoch();
        m_videoBeginFlag = false;
    }

    const qint64 pts = QDateTime::currentMSecsSinceEpoch() - m_videoBeginTime;
    videoDataQuene_Input(picture_buf, buffer_size, pts);
}

void SaveVideoFileThread::slot_writeAudioFrameData(uint8_t *picture_buf, int buffer_size)
{
    if (picture_buf == nullptr)
        return;

    if (!m_recording || m_isStop || buffer_size <= 0)
    {
        free(picture_buf);
        return;
    }

    // 视频还没出第一帧时先丢音频, 避免音频抢跑导致开头音画不同步
    if (m_videoBeginFlag && m_avFormat.isContainVideo)
    {
        free(picture_buf);
        return;
    }

    audioDataQuene_Input(picture_buf, buffer_size);
}

// ==================== 4.1 结束直播 ====================
bool SaveVideoFileThread::slot_closeRecord()
{
    {
        QMutexLocker locker(&m_mutex);
        m_isStop = true;
    }
    // 先停止接收新数据, 队列才能排空
    m_recording = false;
    m_waitCondition.wakeAll();

    if (!isRunning())
        return true;

    if (!wait(3000))
    {
        // 线程卡在网络写里（rw_timeout 5s 或 TCP 重传）时，
        // 这里绝不能无限等：GUI 线程一挂，定时器和界面全停。
        // 析构路径上不能只返回 false：QThread 带着"仍在运行"被销毁会 __fastfail。
        // 这里作为最后手段强制结束（会丢几帧、跳过 FFmpeg 清理，但不会崩进程）。
        qWarning("[live] 推流线程 3 秒内未退出，强制终止");
        terminate();
        wait(800);
        return !isRunning();
    }
    return true;
}

// ==================== 2.5 写数据线程: 谁 pts 小先写谁 ====================
void SaveVideoFileThread::run()
{
    if (!openOutput())
    {
        closeOutput();
        clearQueues();
        m_recording = false;
        Q_EMIT SIG_recordError(QStringLiteral("无法连接直播服务器，请检查地址与网络"));
        return;
    }

    Q_EMIT SIG_recordStarted(m_avFormat.fileName);


    for (;;)
    {
        if (m_isStop && videoQueueEmpty() && audioQueueEmpty())
            break;

        // 没有音频时用墙钟节拍输出: 否则稳帧会退化成"尽可能快地重复上一帧"
        if (!m_haveAudio && m_videoBeginTime > 0)
        {
            const qint64 elapsed = QDateTime::currentMSecsSinceEpoch() - m_videoBeginTime;
            if (elapsed + 20 < m_videoPts)
            {
                QMutexLocker locker(&m_mutex);
                m_waitCondition.wait(&m_mutex, 5);
                continue;
            }
        }

        // 收尾: 不再比较 pts, 把两个队列里剩下的帧直接写完
        // (正常播放时视频可能已经跑到音频前面, 再按 pts 比较会互相等死)
        if (m_isStop)
        {
            if (!audioQueueEmpty())
                write_audio_frame(m_oc, &m_audio_st);
            else if (!videoQueueEmpty())
                write_video_frame(m_oc, &m_video_st, m_videoPts);
            continue;
        }

        bool wrote = false;
        const bool videoTurn = m_haveVideo
                && (!m_haveAudio
                    || av_compare_ts(m_video_st.next_pts, m_video_st.enc->time_base,
                                     m_audio_st.next_pts, m_audio_st.enc->time_base) <= 0);

        if (videoTurn)
        {
            wrote = write_video_frame(m_oc, &m_video_st, m_videoPts);
            // 视频队列还没攒到第一帧, 先去写音频, 不要干等
            if (!wrote && m_haveAudio)
                wrote = write_audio_frame(m_oc, &m_audio_st);
        }
        else if (m_haveAudio)
        {
            wrote = write_audio_frame(m_oc, &m_audio_st);
        }

        if (!wrote)
        {
            QMutexLocker locker(&m_mutex);
            m_waitCondition.wait(&m_mutex, 5);
        }
    }

    closeOutput();
    clearQueues();
    m_recording = false;

    Q_EMIT SIG_recordFinished(m_avFormat.fileName, m_frameCount);
}

bool SaveVideoFileThread::openOutput()
{
    if (m_avFormat.fileName.isEmpty())
    {
        Q_EMIT SIG_recordError(QStringLiteral("直播地址为空"));
        return false;
    }

    const QByteArray target = m_avFormat.fileName.toUtf8();

    // 推流地址(rtmp/rtmps)固定使用 flv 封装
    const QString lower = m_avFormat.fileName.toLower();
    const bool isNetworkTarget = lower.startsWith(QStringLiteral("rtmp://"))
            || lower.startsWith(QStringLiteral("rtmps://"))
            || lower.startsWith(QStringLiteral("rtmpt://"));

    if (isNetworkTarget)
    {
        avformat_alloc_output_context2(&m_oc, nullptr, "flv", target.constData());
    }
    else
    {
        avformat_alloc_output_context2(&m_oc, nullptr, nullptr, target.constData());
    }

    if (m_oc == nullptr)
    {
        Q_EMIT SIG_recordError(QStringLiteral("创建输出上下文失败"));
        return false;
    }
    m_fmt = m_oc->oformat;

    // 直播推流: 打包后立即发出, 降低延迟
    if (isNetworkTarget)
        m_oc->flags |= AVFMT_FLAG_FLUSH_PACKETS;

    /* Add the video stream using the default format codecs and initialize the codec. */
    if (m_avFormat.isContainVideo)
    {
        add_video_stream(&m_video_st, m_oc, &m_videoCodec, AV_CODEC_ID_H264);
        if (m_video_st.st == nullptr || m_video_st.enc == nullptr)
        {
            Q_EMIT SIG_recordError(QStringLiteral("创建视频流失败"));
            return false;
        }
        m_haveVideo = true;
    }

    // 音频流(AAC)必须在 write_header 之前加好
    if (m_avFormat.isContainAudio)
    {
        add_audio_stream(&m_audio_st, m_oc, &m_audioCodec, AV_CODEC_ID_AAC);
        if (m_audio_st.st == nullptr || m_audio_st.enc == nullptr)
        {
            Q_EMIT SIG_recordError(QStringLiteral("创建音频流失败"));
            return false;
        }
        m_haveAudio = true;
    }

    if (m_haveVideo)
    {
        open_video(m_oc, m_videoCodec, &m_video_st);
        if (m_video_st.enc == nullptr || m_video_st.frame == nullptr)
        {
            Q_EMIT SIG_recordError(QStringLiteral("打开编码器失败"));
            return false;
        }
    }

    if (m_haveAudio)
    {
        open_audio(m_oc, m_audioCodec, &m_audio_st);
        if (m_audio_st.enc == nullptr || m_audio_st.frame == nullptr)
        {
            Q_EMIT SIG_recordError(QStringLiteral("打开音频编码器失败"));
            return false;
        }
    }

    av_dump_format(m_oc, 0, target.constData(), 1);

    /* open the output file, if needed */
    if (!(m_fmt->flags & AVFMT_NOFILE))
    {
        AVDictionary *ioOpts = nullptr;
        if (isNetworkTarget)
        {
            // 不能设读写超时：推流方向服务端基本不回数据，
            // 读侧静默 5 秒就会判定超时并断开（实测每次直播 5 秒必断）。
            // 链路卡死改由上层写看门狗（8 秒无成功写入）检测。
            av_dict_set(&ioOpts, "rw_timeout", "0", 0);
            // RTMPS 走自签证书：跳过证书链校验（换成正规证书后应删掉这行）
            if (target.startsWith("rtmps://"))
                av_dict_set(&ioOpts, "tls_verify", "0", 0);
        }

        const int ret = avio_open2(&m_oc->pb, target.constData(), AVIO_FLAG_WRITE,
                                   nullptr, &ioOpts);
        av_dict_free(&ioOpts);
        if (ret < 0)
        {
            Q_EMIT SIG_recordError(QStringLiteral("无法连接直播服务器: %1").arg(m_avFormat.fileName));
            return false;
        }
    }

    /* Write the stream header, if any. */
    const int ret = avformat_write_header(m_oc, nullptr);
    if (ret < 0)
    {
        Q_EMIT SIG_recordError(QStringLiteral("写入流头失败"));
        return false;
    }

    return true;
}

// ==================== 1.2 添加视频流函数 ====================
void SaveVideoFileThread::add_video_stream(OutputStream *ost, AVFormatContext *oc,
                                           AVCodec **codec, AVCodecID codec_id)
{
    /* find the encoder */
    *codec = avcodec_find_encoder_by_name("libx264");
    if (*codec == nullptr || (*codec)->id != codec_id)
        *codec = avcodec_find_encoder(codec_id);
    if (*codec == nullptr)
    {
        Q_EMIT SIG_recordError(QStringLiteral("找不到编码器: %1")
                               .arg(QString::fromUtf8(avcodec_get_name(codec_id))));
        return;
    }

    ost->st = avformat_new_stream(oc, nullptr);
    if (ost->st == nullptr)
    {
        Q_EMIT SIG_recordError(QStringLiteral("无法分配视频流"));
        return;
    }
    ost->st->id = oc->nb_streams - 1;

    AVCodecContext *c = avcodec_alloc_context3(*codec);
    if (c == nullptr)
    {
        Q_EMIT SIG_recordError(QStringLiteral("无法分配编码上下文"));
        return;
    }
    ost->enc = c;

    c->codec_id = codec_id;
    c->bit_rate = m_avFormat.bitRate;
    /* Resolution must be a multiple of two. */
    c->width = m_avFormat.width;
    c->height = m_avFormat.height;
    /* timebase: 时间戳的基本单位, 固定帧率下为 1/framerate */
    ost->st->time_base = { 1, m_avFormat.frameRate };
    c->time_base = ost->st->time_base;

    c->gop_size = 12; /* emit one intra frame every twelve frames at most */
    c->pix_fmt = STREAM_PIX_FMT;
    c->max_b_frames = 0; /* 实时编码不使用 B 帧 */

    /* Some formats want stream headers to be separate. */
    if (oc->oformat->flags & AVFMT_GLOBALHEADER)
        c->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
}

// ==================== 1.3 添加音频流函数 (PDF 7-2) ====================
void SaveVideoFileThread::add_audio_stream(OutputStream *ost, AVFormatContext *oc,
                                           AVCodec **codec, AVCodecID codec_id)
{
    /* find the encoder: AAC 用 ffmpeg 自带的编码器, 不依赖外部库 */
    *codec = avcodec_find_encoder(codec_id);
    if (*codec == nullptr)
    {
        Q_EMIT SIG_recordError(QStringLiteral("找不到音频编码器: %1")
                               .arg(QString::fromUtf8(avcodec_get_name(codec_id))));
        return;
    }

    ost->st = avformat_new_stream(oc, nullptr);
    if (ost->st == nullptr)
    {
        Q_EMIT SIG_recordError(QStringLiteral("无法分配音频流"));
        return;
    }
    ost->st->id = oc->nb_streams - 1;

    AVCodecContext *c = avcodec_alloc_context3(*codec);
    if (c == nullptr)
    {
        Q_EMIT SIG_recordError(QStringLiteral("无法分配音频编码上下文"));
        return;
    }
    ost->enc = c;

    c->codec_id = codec_id;
    c->sample_fmt = AV_SAMPLE_FMT_FLTP;         // AAC 只吃平面浮点格式
    c->bit_rate = m_avFormat.audioBitRate > 0 ? m_avFormat.audioBitRate : AUDIO_BIT_RATE;
    c->sample_rate = AUDIO_SAMPLE_RATE;
    // 先定声道布局, 再算声道数(PDF 里这两行顺序反了, channels 会算成 0)
    c->channel_layout = AV_CH_LAYOUT_STEREO;
    c->channels = av_get_channel_layout_nb_channels(c->channel_layout);

    ost->st->time_base = { 1, c->sample_rate };
    c->time_base = ost->st->time_base;

    if (oc->oformat->flags & AVFMT_GLOBALHEADER)
        c->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
}

// ==================== 1.4 打开视频编码器 ====================
void SaveVideoFileThread::open_video(AVFormatContext *oc, AVCodec *codec, OutputStream *ost)
{
    AVCodecContext *c = ost->enc;
    AVDictionary *opt = nullptr;
    Q_UNUSED(oc)

    av_dict_set(&opt, "preset", "superfast", 0);
    av_dict_set(&opt, "tune", "zerolatency", 0); // 实现实时编码

    c->thread_count = 4;

    /* open the codec */
    const int ret = avcodec_open2(c, codec, &opt);
    av_dict_free(&opt);
    if (ret < 0)
    {
        Q_EMIT SIG_recordError(QStringLiteral("打开视频编码器失败"));
        return;
    }

    /* allocate and init a re-usable frame */
    ost->frame = av_frame_alloc();
    if (ost->frame == nullptr)
    {
        Q_EMIT SIG_recordError(QStringLiteral("分配编码帧失败"));
        return;
    }
    ost->frame->format = c->pix_fmt;
    ost->frame->width = c->width;
    ost->frame->height = c->height;

    ost->frameBufferSize = av_image_get_buffer_size(c->pix_fmt, c->width, c->height, 1);
    ost->frameBuffer = static_cast<uint8_t *>(av_malloc(ost->frameBufferSize));
    if (ost->frameBuffer == nullptr)
    {
        Q_EMIT SIG_recordError(QStringLiteral("分配编码缓冲区失败"));
        return;
    }
    av_image_fill_arrays(ost->frame->data, ost->frame->linesize, ost->frameBuffer,
                         c->pix_fmt, c->width, c->height, 1);

    /* copy the stream parameters to the muxer */
    if (avcodec_parameters_from_context(ost->st->codecpar, c) < 0)
        Q_EMIT SIG_recordError(QStringLiteral("复制编码参数失败"));
}

// ==================== 1.5 打开音频编码器 (PDF 7-2) ====================
void SaveVideoFileThread::open_audio(AVFormatContext *oc, AVCodec *codec, OutputStream *ost)
{
    AVCodecContext *c = ost->enc;
    Q_UNUSED(oc)

    if (avcodec_open2(c, codec, nullptr) < 0)
    {
        Q_EMIT SIG_recordError(QStringLiteral("打开音频编码器失败"));
        return;
    }

    // AAC 打开后 frame_size 固定是 1024 个采样点
    if (c->frame_size <= 0)
    {
        Q_EMIT SIG_recordError(QStringLiteral("音频编码器帧大小异常"));
        return;
    }

    ost->frame = av_frame_alloc();
    if (ost->frame == nullptr)
    {
        Q_EMIT SIG_recordError(QStringLiteral("分配音频帧失败"));
        return;
    }
    ost->frame->format = c->sample_fmt;
    ost->frame->channel_layout = c->channel_layout;
    ost->frame->sample_rate = c->sample_rate;
    ost->frame->nb_samples = c->frame_size;

    // align 用 1: 平面之间不留填充, 与采集端投递的 4096+4096 布局完全一致
    ost->frameBufferSize = av_samples_get_buffer_size(nullptr, c->channels, c->frame_size,
                                                      c->sample_fmt, 1);
    ost->frameBuffer = static_cast<uint8_t *>(av_malloc(ost->frameBufferSize));
    if (ost->frameBuffer == nullptr)
    {
        Q_EMIT SIG_recordError(QStringLiteral("分配音频缓冲区失败"));
        return;
    }
    av_samples_fill_arrays(ost->frame->data, ost->frame->linesize, ost->frameBuffer,
                           c->channels, ost->frame->nb_samples, c->sample_fmt, 1);

    qDebug() << "音频单帧字节数:" << ost->frameBufferSize
             << "采样点:" << ost->frame->nb_samples;

    if (avcodec_parameters_from_context(ost->st->codecpar, c) < 0)
        Q_EMIT SIG_recordError(QStringLiteral("复制音频编码参数失败"));
}

// ==================== 2.6 写视频帧(含稳帧) ====================
bool SaveVideoFileThread::write_video_frame(AVFormatContext *oc, OutputStream *ost, int64_t time)
{
    if (ost->frame == nullptr || ost->frameBuffer == nullptr)
        return false;

    // 按"下一帧应有的时间"取数据, 比它早的帧已经在 get 里被淘汰
    BufferDataNode *node = videoDataQuene_get(time);
    if (node == nullptr)
    {
        // 视频帧不够: 重复上一帧, 保证帧率稳定不跳
        if (m_lastVideoNode == nullptr)
            return false;
        node = m_lastVideoNode;
    }
    else if (node != m_lastVideoNode)
    {
        if (m_lastVideoNode != nullptr)
        {
            av_free(m_lastVideoNode->buffer);
            free(m_lastVideoNode);
        }
        m_lastVideoNode = node;
    }

    const int copySize = node->bufferSize < ost->frameBufferSize
            ? node->bufferSize : ost->frameBufferSize;
    memcpy(ost->frameBuffer, node->buffer, static_cast<size_t>(copySize));

    ost->frame->pts = ost->next_pts++;
    write_frame(oc, ost->enc, ost->st, ost->frame, m_videoPts, ost);
    ++m_frameCount;

    return true;
}

// ==================== 2.7 写音频帧 ====================
bool SaveVideoFileThread::write_audio_frame(AVFormatContext *oc, OutputStream *ost)
{
    if (ost->frame == nullptr || ost->frameBuffer == nullptr)
        return false;

    BufferDataNode *node = audioDataQuene_get();
    if (node == nullptr)
        return false;

    const int copySize = node->bufferSize < ost->frameBufferSize
            ? node->bufferSize : ost->frameBufferSize;
    memcpy(ost->frameBuffer, node->buffer, static_cast<size_t>(copySize));

    // 音频帧的缓冲由采集端 malloc 分配
    free(node->buffer);
    free(node);

    // 时间基是 1/采样率, pts 直接用已写入的采样点数;
    // next_pts 必须同步累加, run() 里 av_compare_ts 靠它判断音频的进度
    ost->frame->pts = ost->next_pts;
    ost->next_pts += ost->frame->nb_samples;

    write_frame(oc, ost->enc, ost->st, ost->frame, m_audioPts, ost);
    ++m_audioFrameCount;

    return true;
}

// ==================== 编码并写入流 ====================
int SaveVideoFileThread::write_frame(AVFormatContext *fmt_ctx, AVCodecContext *c,
                                     AVStream *st, AVFrame *frame, int64_t &pts,
                                     OutputStream *ost)
{
    if (fmt_ctx == nullptr || c == nullptr || st == nullptr)
        return -1;

    if (m_streamDead)
        return -1;   // 已判定断流，等上层换票后重新开始

    // frame 传 nullptr 表示冲刷编码器里的缓存帧
    int ret = avcodec_send_frame(c, frame);
    if (ret < 0 && ret != AVERROR_EOF)
    {
        Q_EMIT SIG_recordError(QStringLiteral("编码失败: %1").arg(QString::number(ret)));
        return -1;
    }

    AVPacket *pkt = av_packet_alloc();
    if (pkt == nullptr)
        return -1;

    while (ret >= 0)
    {
        ret = avcodec_receive_packet(c, pkt);
        if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF)
            break;
        if (ret < 0)
        {
            Q_EMIT SIG_recordError(QStringLiteral("获取编码数据包失败"));
            break;
        }

        /* rescale output packet timestamp values from codec to stream timebase */
        av_packet_rescale_ts(pkt, c->time_base, st->time_base);
        pkt->stream_index = st->index;

        // 记下"下一帧应有的时间"(ms): 视频稳帧按它取数据
        if (ost != nullptr)
        {
            // 用编码器的时间基换算成毫秒: avformat_write_header 可能改写 st->time_base
            // (flv 会把它改成 1/1000), 用 st->time_base 算出来的目标时间会是错的
            const AVRational ms_base = { 1, 1000 };
            pts = av_rescale_q(ost->next_pts, c->time_base, ms_base);
        }

        const int werr = av_interleaved_write_frame(fmt_ctx, pkt);
        if (werr < 0)
        {
            if (m_writeFailures == 0)
            {
                char eb[AV_ERROR_MAX_STRING_SIZE] = {0};
                av_strerror(werr, eb, sizeof(eb));
                qWarning("[push] 写帧失败 err=%d (%s) stream=%d size=%d",
                         werr, eb, pkt->stream_index, pkt->size);
            }
            // 连续失败说明链路断了：报一次错并退出循环，交给上层换票重连。
            // （原来每帧都发一次信号，既刷屏又拿不到"断流"这个明确时机）
            if (++m_writeFailures >= 3)
            {
                m_streamDead = true;
                Q_EMIT SIG_recordError(QStringLiteral("推送数据帧失败"));
                av_packet_unref(pkt);
                break;
            }
        }
        else
        {
            m_writeFailures = 0;
            m_lastWrite.restart();
        }

        av_packet_unref(pkt);
    }

    av_packet_free(&pkt);
    return ret == AVERROR_EOF ? 1 : 0;
}

void SaveVideoFileThread::closeOutput()
{
    if (m_oc == nullptr)
        return;

    const bool hasStream = m_fmt != nullptr && !(m_fmt->flags & AVFMT_NOFILE)
                           && m_oc->pb != nullptr;

    // 冲刷编码器中的缓存帧(传 nullptr 让编码器把剩余数据吐出来)
    if (m_haveVideo && m_video_st.enc != nullptr)
    {
        int64_t flushPts = m_videoPts;
        write_frame(m_oc, m_video_st.enc, m_video_st.st, nullptr, flushPts, &m_video_st);
    }
    if (m_haveAudio && m_audio_st.enc != nullptr)
    {
        int64_t flushPts = m_audioPts;
        write_frame(m_oc, m_audio_st.enc, m_audio_st.st, nullptr, flushPts, &m_audio_st);
    }

    /* Write the trailer, if any. The trailer must be written before you
     * close the CodecContexts open when you wrote the header. */
    if (hasStream)
        av_write_trailer(m_oc);

    /* Close each codec. */
    if (m_haveVideo)
        close_stream(m_oc, &m_video_st);
    if (m_haveAudio)
        close_stream(m_oc, &m_audio_st);

    if (hasStream)
        avio_closep(&m_oc->pb);

    /* free the stream */
    avformat_free_context(m_oc);
    m_oc = nullptr;
    m_fmt = nullptr;
    m_haveVideo = false;
    m_haveAudio = false;
}

// ==================== 4.2 回收缓冲区 ====================
void SaveVideoFileThread::close_stream(AVFormatContext *oc, OutputStream *ost)
{
    Q_UNUSED(oc)

    avcodec_free_context(&ost->enc);
    // 回收视频/音频缓冲区
    if (ost->frameBuffer != nullptr)
    {
        av_free(ost->frameBuffer);
        ost->frameBuffer = nullptr;
    }
    av_frame_free(&ost->frame);
    av_frame_free(&ost->tmp_frame);
    if (ost->sws_ctx != nullptr)
    {
        sws_freeContext(ost->sws_ctx);
        ost->sws_ctx = nullptr;
    }
    if (ost->swr_ctx != nullptr)
        swr_free(&ost->swr_ctx);
}
