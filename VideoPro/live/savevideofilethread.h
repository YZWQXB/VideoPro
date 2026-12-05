#ifndef SAVEVIDEOFILETHREAD_H
#define SAVEVIDEOFILETHREAD_H

#include <QElapsedTimer>
#include <QThread>
#include <QMutex>
#include <QWaitCondition>
#include <QList>
#include <QString>

#include "common.h"

/// 队列节点(PDF 7-3): 一帧数据 + 入队时间, 时间是稳帧的依据
struct BufferDataNode
{
    uint8_t *buffer;   // 视频帧为 YUV420P(av_malloc), 音频帧为 FLTP(malloc)
    int bufferSize;
    int64_t time;      // 视频帧入队时刻(ms), 音频帧不使用
};

/// 编码参数
struct STRU_AV_FORMAT
{
    QString fileName;      // 直播推流地址(rtmp://)
    int width;             // 视频宽度
    int height;            // 视频高度
    int frameRate;         // 帧率
    int bitRate;           // 视频码率
    bool isContainVideo;   // 是否包含视频流
    bool isContainAudio;   // 是否包含音频流
    int audioBitRate;      // 音频码率

    STRU_AV_FORMAT()
        : width(VIDEO_WIDTH)
        , height(VIDEO_HEIGHT)
        , frameRate(FRAME_RATE)
        , bitRate(_DEF_VIDEO_BITRATE_RATE)
        , isContainVideo(true)
        , isContainAudio(true)
        , audioBitRate(AUDIO_BIT_RATE)
    {
    }
};

/// 输出流(参考 ffmpeg muxing.c)
struct OutputStream
{
    AVStream *st;
    AVCodecContext *enc;
    AVFrame *frame;
    AVFrame *tmp_frame;
    SwsContext *sws_ctx;
    SwrContext *swr_ctx;
    uint8_t *frameBuffer;
    int frameBufferSize;
    int64_t next_pts;

    OutputStream()
        : st(nullptr)
        , enc(nullptr)
        , frame(nullptr)
        , tmp_frame(nullptr)
        , sws_ctx(nullptr)
        , swr_ctx(nullptr)
        , frameBuffer(nullptr)
        , frameBufferSize(0)
        , next_pts(0)
    {
    }
};

/**
 * @brief 编码 + 推流线程(PDF 7-2 的音频编码 + 7-3 的双队列/同步/稳帧)
 *
 * 采集端不再直接写流, 而是把一帧数据连同时间戳投进队列; 本线程的 run() 里同时持有
 * 视频队列和音频队列, 用 av_compare_ts 比较两边的下一个 pts, 谁的早先写谁的,
 * 这样视音频在流里的时间轴就是对齐的。
 *
 * 稳帧: 视频按"下一帧应有的时间"取数据, 取不到就重复上一帧, 多出来的旧帧直接丢弃,
 * 避免定时器抖动导致的跳帧/卡顿。
 */
class SaveVideoFileThread : public QThread
{
    Q_OBJECT

public:
    explicit SaveVideoFileThread(QObject *parent = nullptr);
    ~SaveVideoFileThread() override;

    bool isRecording() const;
    /// 距上次成功写入的毫秒数；静默断网时写调用会长时间不返回，
    /// 靠这个让上层用看门狗判定断流（TCP 重传可能几分钟才报错）
    qint64 msSinceLastWrite() const;

private:
    mutable QElapsedTimer m_lastWrite;   ///< 最后一次成功写帧的时刻
    int  m_writeFailures = 0;   ///< 连续写失败次数，达到阈值即判定断流
    bool m_streamDead = false;  ///< 已判定断流：后续帧直接丢弃，只报一次错

signals:
    void SIG_recordError(QString msg);
    void SIG_recordStarted(QString url);
    void SIG_recordFinished(QString url, qint64 frameCount);

public slots:
    /// 做编码之前的准备并启动编码线程
    void slot_setInfo(const STRU_AV_FORMAT &format);
    /// 采集到的一帧视频数据(YUV420P), 函数内接管 picture_buf
    void slot_writeVideoFrame(uint8_t *picture_buf, int buffer_size);
    /// 采集到的一帧音频数据(FLTP), 函数内接管 picture_buf
    void slot_writeAudioFrameData(uint8_t *picture_buf, int buffer_size);
    /// 结束直播: 停止采集 -> 冲刷队列 -> 断开连接
    /// 结束推流；返回 true 表示线程已退出。
    /// 有界等待（3 秒）：网络卡死时不能把 GUI 线程无限挂起。
    bool slot_closeRecord();

protected:
    void run() override;

private:
    // ---- 队列(7-3) ----
    void videoDataQuene_Input(uint8_t *buffer, int size, int64_t time);
    BufferDataNode *videoDataQuene_get(int64_t time);
    void audioDataQuene_Input(uint8_t *buffer, int size);
    BufferDataNode *audioDataQuene_get();
    bool videoQueueEmpty();
    bool audioQueueEmpty();
    void clearQueues();

    // ---- 建流/编码 ----
    void add_video_stream(OutputStream *ost, AVFormatContext *oc,
                          AVCodec **codec, AVCodecID codec_id);
    void add_audio_stream(OutputStream *ost, AVFormatContext *oc,
                          AVCodec **codec, AVCodecID codec_id);
    void open_video(AVFormatContext *oc, AVCodec *codec, OutputStream *ost);
    void open_audio(AVFormatContext *oc, AVCodec *codec, OutputStream *ost);
    bool write_video_frame(AVFormatContext *oc, OutputStream *ost, int64_t time);
    bool write_audio_frame(AVFormatContext *oc, OutputStream *ost);
    int write_frame(AVFormatContext *fmt_ctx, AVCodecContext *c,
                    AVStream *st, AVFrame *frame, int64_t &pts, OutputStream *ost);
    void close_stream(AVFormatContext *oc, OutputStream *ost);

    bool openOutput();
    void closeOutput();

    STRU_AV_FORMAT m_avFormat;
    AVFormatContext *m_oc;
    AVOutputFormat *m_fmt;
    AVCodec *m_videoCodec;
    AVCodec *m_audioCodec;
    OutputStream m_video_st;
    OutputStream m_audio_st;
    bool m_haveVideo;
    bool m_haveAudio;

    // 待编码队列
    QList<BufferDataNode *> m_videoDataList;
    QList<BufferDataNode *> m_audioDataList;
    QMutex m_videoMutex;
    QMutex m_audioMutex;
    BufferDataNode *m_lastVideoNode; // 稳帧: 重复上一帧用的节点

    QMutex m_mutex;
    QWaitCondition m_waitCondition;
    bool m_isStop;         // 结束标志, run() 见标志后把队列写完再退出
    bool m_recording;      // 是否还在接收采集数据
    bool m_videoBeginFlag; // 首帧视频尚未到达
    qint64 m_videoBeginTime; // 首帧视频的时间(ms)
    int64_t m_videoPts;    // 下一帧视频应有的时间(ms), 稳帧按它取数据
    int64_t m_audioPts;    // 音频已写到的位置(ms)
    qint64 m_frameCount;   // 已推送视频帧数
    qint64 m_audioFrameCount; // 已推送音频帧数

};

#endif // SAVEVIDEOFILETHREAD_H
