#ifndef VIDEOPLAYER_H
#define VIDEOPLAYER_H

#include <QThread>
#include <QImage>
#include <QCoreApplication>
#include <QAtomicInt>
#include "PackQueue.h"

#define AVCODEC_MAX_AUDIO_FRAME_SIZE 192000 //1 second of 48khz 32bit audio
#define SDL_AUDIO_BUFFER_SIZE 1024 //

class VideoPlayer ;

enum PlayerState
{
    Playing = 0,
    Pause,
    Stop
};

typedef struct VideoState {
    AVFormatContext *pFormatCtx;//相当于视频"文件指针"
    ///////////////音频///////////////////////////////////
    AVStream *audio_st; //音频流
    PacketQueue *audioq;//音频缓冲队列
    AVCodecContext *pAudioCodecCtx ;//音频解码器信息指针
    int audioStream;//视频音频流索引
    double audio_clock; ///<pts of last decoded frame 音频时钟
    SDL_AudioDeviceID audioID; //音频 ID
    AVFrame out_frame; //设置参数，供音频解码后的 swr_alloc_set_opts 使用。
    AVFrame *audioFrame; //音频解码帧
    uint8_t audio_buf[(AVCODEC_MAX_AUDIO_FRAME_SIZE * 3) / 2]; //音频解码缓冲
    unsigned int audio_buf_size; //音频解码缓冲大小
    unsigned int audio_buf_index; //音频解码缓冲索引
    int volume; //音量 0-100
    /////////////////////////////////////////////////////
    ///////////////视频///////////////////////////////////
    AVStream *video_st; //视频流
    PacketQueue *videoq;//视频队列
    AVCodecContext *pCodecCtx ;//音频解码器信息指针
    int videoStream;//视频音频流索引
    double video_clock; ///<pts of last decoded frame 视频时钟
    SDL_Thread *video_tid; //视频线程 id
    //////////////////////////////////////////////////////
    /// 播放控制的变量
    bool isPause=false;//暂停标志
    bool quit=false; //停止
    bool readFinished=true; //读线程文件读取完毕
    bool readThreadFinished=true; //读取线程是否结束
    bool videoThreadFinished=true; // 视频线程是否结束
    /////////////////////////////////////////////////////
    //// 跳转相关的变量
    int seek_req; //跳转标志 -- 读线程
    int64_t seek_pos; //跳转的位置 -- 微秒
    int seek_flag_audio;//跳转标志 -- 用于音频线程中
    int seek_flag_video;//跳转标志 -- 用于视频线程中
    double seek_time; //跳转的时间(秒) 值和 seek_pos 是一样的
    //////////////////////////////////////////////////////
    int64_t start_time; //单位 微秒
    VideoState()
    {
        audio_clock = video_clock = start_time = 0;
        volume = 100;
    }
    VideoPlayer* m_player;//用于调用函数
} VideoState;

class VideoPlayer : public QThread
{
    Q_OBJECT

signals:
    void SIG_getOneImage(QImage img);
    void SIG_PlayerStateChanged(int state);
    void SIG_TotalTime(qint64 uSec);

public:
    VideoPlayer();
    ~VideoPlayer(){
        stop(true);
    }

    void run();

    void setFileName(const QString &newFileName);

    ///播放控制
    void play();

    void pause();

    void stop( bool isWait);

    void setVolume(int volume);

    double getCurrentTime();


    int64_t getTotalTime();

    void seek(int64_t pos);

    PlayerState playerstate() const;



public slots:
    void SendGetOneImage(QImage &img);
private:
    QString m_fileName;
    VideoState m_videoState;
    PlayerState m_playerState;

    /// stop() 是在 run() 执行期间调用的（关窗竞态），下一轮 run 必须保留 quit=1。
    /// 与之相对：playMedia() 在开播前先 stop()，这次不该把 quit 带进新一轮，
    /// 否则 FFmpeg 的中断回调会在 avformat_open_input 里立刻返回 AVERROR_EXIT。
    bool m_quitDuringRun = false;
    /// 打开流阶段（<3）中断回调必须返回 0：FFmpeg 4.2 在 HTTPS 打开路径里
    /// 收到中断会原地忙等，线程退不出来。开流成功后再响应 quit/seek。
    QAtomicInt m_phase;
    int m_volume;

};

#endif // VIDEOPLAYER_H
