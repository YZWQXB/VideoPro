#include "videoplayer.h"
#include "PackQueue.h"
#include <QDateTime>
#include <QDebug>
#include <QCoreApplication>
#include <QAtomicInt>
#include <time.h>

#define FLUSH_DATA "FLUSH"

//AVFrame wanted_frame;
//PacketQueue audio_queue;
//int quit = 0;

extern "C"
{
#include "libavcodec/avcodec.h"
#include "libavformat/avformat.h"
#include "libavutil/pixfmt.h"
#include "libswscale/swscale.h"
#include "libavformat/avformat.h"
#include "libavdevice/avdevice.h"
#include "libswresample/swresample.h"
#include "libavutil/time.h"
#include "SDL.h"
}

void audio_callback(void *userdata, Uint8 *stream, int len);
int audio_decode_frame(VideoState *is, uint8_t *audio_buf, int buf_size);
int find_stream_index(AVFormatContext *pformat_ctx, int *video_stream, int *audio_stream);
double synchronize_video(VideoState *is, AVFrame *src_frame, double pts);

// 调试用：记录 seek 请求时刻，用来量跳转延迟
static qint64 g_seekReqMs = 0;

// 回调函数的参数，时间和有无流的判断
typedef struct {
    time_t lasttime;
    bool connected;
    bool *quit;     // 指向 VideoState::quit：停止播放时立刻打断阻塞中的网络读
    int  *seekFlag; // 指向 VideoState::seek_req：跳转时也要立刻打断，否则要等这次读超时
    QAtomicInt *phase; // 播放阶段：<3 为打开流阶段（不响应中断），>=3 已开流
} Runner;

// 回调函数
int interrupt_callback(void *p)
{
    Runner *r = (Runner *)p;
    // 打开流阶段不响应中断：FFmpeg 4.2 在 HTTPS 打开路径里收到中断回调返回 1
    // 会原地忙等（实测 2.5 秒被调用 4700 万次仍卡在 open），线程永远退不出来。
    // 这一阶段交给 timeout/rw_timeout 兜底，开流成功后再响应 quit/seek。
    if (r->phase != nullptr && r->phase->loadAcquire() < 3)
        return 0;
    // 已经请求停止：无论处于什么阶段都要立刻返回，否则 av_read_frame 会一直阻塞，
    // stop(true) 里等 readThreadFinished 的死循环就永远退不出来（表现为点关闭没反应/进程退不掉）
    if (r->quit != nullptr && *r->quit)
        return 1;
    // 跳转请求一旦置位就打断当前阻塞读，让读线程马上处理 seek（这是拖动延迟的主因）
    if (r->seekFlag != nullptr && *r->seekFlag != 0)
    {
        if (qEnvironmentVariableIsSet("VP_SEEK_DEBUG"))
        {
            static int n = 0;
            if (++n % 20 == 1)
            {
                fprintf(stderr, "[seek] interrupt fired x%d\n", n);
                fflush(stderr);
            }
        }
        return 1;
    }
    if (r->lasttime > 0)
    {
        if (time(NULL) - r->lasttime > 5 && !r->connected)
        {
            // 等待超过 5s 则中断
            return 1;
        }
    }
    return 0;
}

VideoPlayer::VideoPlayer()
{
    //把 ffmpeg 和 SDL 的初始化移动到构造的位置, 避免每次播放重复初始化
    av_register_all();
    //网络模块初始化
    avformat_network_init();
    avdevice_register_all();
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_TIMER))
    {
        qDebug()<< "Couldn't init SDL: " << SDL_GetError() ;
    }
    m_volume = 100;
    m_videoState.readThreadFinished = true;
    m_playerState = PlayerState::Stop;
}

//视频解码线程函数
int video_thread(void *arg)
{
    VideoState *is = (VideoState *) arg;
    AVPacket pkt1, *packet = &pkt1;
    int ret, got_picture, numBytes;
    double video_pts = 0; //当前视频的 pts
    double audio_pts = 0; //音频 pts
    ///解码视频相关
    AVFrame *pFrame, *pFrameRGB;
    uint8_t *out_buffer_rgb; //解码后的 rgb 数据
    struct SwsContext *img_convert_ctx; //用于解码后的视频格式转换
    AVCodecContext *pCodecCtx = is->pCodecCtx; //视频解码器
    pFrame = av_frame_alloc();
    pFrameRGB = av_frame_alloc();
    ///这里我们改成了 将解码后的 YUV 数据转换成 RGB32
    img_convert_ctx = sws_getContext(pCodecCtx->width, pCodecCtx->height,
                                     pCodecCtx->pix_fmt, pCodecCtx->width, pCodecCtx->height,
                                     AV_PIX_FMT_RGB32, SWS_BICUBIC, NULL, NULL, NULL);
    // 实测崩溃：网络被打断时 avformat_find_stream_info 只打一行
    // "Could not find codec parameters ... unspecified size" 仍返回 0，
    // 上下文宽高为 0 / 像素格式为 NONE，sws_getContext 触发
    // "Assertion desc failed at src/libswscale/swscale_internal.h" 直接 abort。
    // 参数不完整或 sws 创建失败就立刻收尾，绝不带着空上下文去 sws_scale。
    if (img_convert_ctx == nullptr
            || pCodecCtx->width <= 0 || pCodecCtx->height <= 0)
    {
        qWarning("[player] 视频参数无效(%dx%d, fmt=%d)，解码线程退出",
                 pCodecCtx->width, pCodecCtx->height, int(pCodecCtx->pix_fmt));
        if (img_convert_ctx != nullptr)
            sws_freeContext(img_convert_ctx);
        av_frame_free(&pFrame);
        av_frame_free(&pFrameRGB);
        is->videoThreadFinished = true;
        return 0;
    }
    numBytes = avpicture_get_size(AV_PIX_FMT_RGB32,
                                  pCodecCtx->width,pCodecCtx->height);
    out_buffer_rgb = (uint8_t *) av_malloc(numBytes * sizeof(uint8_t));
    avpicture_fill((AVPicture *) pFrameRGB, out_buffer_rgb, AV_PIX_FMT_RGB32,
                   pCodecCtx->width, pCodecCtx->height);
    while(1)
    {
        if( is->quit ) break;
        if( is->isPause )
        {
            SDL_Delay(10);
            continue;
        }
        if (packet_queue_get(is->videoq, packet, 0) <= 0)
        {
            if( is->readFinished && (is->audioq == NULL || is->audioq->nb_packets == 0))//播放到结束
            {//读线程完毕
                break;
            }else
            {
                SDL_Delay(1); //只是队列里面暂时没有数据而已
                continue;
            }
        }
        //收到这个数据 说明刚刚执行过跳转 现在需要把解码器的数据 清除一下
        if(strcmp((char*)packet->data,FLUSH_DATA) == 0)
        {
            avcodec_flush_buffers(is->video_st->codec);
            av_free_packet(packet);
            is->video_clock = 0; //很关键 , 不清空 向左跳转, 视频帧会等待音频帧
            continue;
        }
        while(1)
        {
            if( is->quit) break;
            if( is->audioq == NULL || is->audioq->size == 0 ) break;
            audio_pts = is->audio_clock;//实现跳转音频视频同步
            video_pts = is->video_clock;
            if (video_pts <= audio_pts) break;
            SDL_Delay(5);
        }
        ret = avcodec_decode_video2(pCodecCtx, pFrame, &got_picture,packet);
        if (ret < 0) {
            av_log(NULL, AV_LOG_ERROR, "Error decoding video frame\n");
            break;
        }
        //获取显示时间 pts
        video_pts = pFrame->pts = pFrame->best_effort_timestamp;
        video_pts *= 1000000 *av_q2d(is->video_st->time_base);

        video_pts = synchronize_video(is, pFrame, video_pts);//视频时钟补偿
        if (is->seek_flag_video)
        {
            //发生了跳转 则跳过关键帧到目的时间的这几帧
            if (video_pts < is->seek_time)
            {
                av_free_packet(packet);
                continue;
            }else
            {
                is->seek_flag_video = 0;
                if (g_seekReqMs > 0 && qEnvironmentVariableIsSet("VP_SEEK_DEBUG"))
                {
                    fprintf(stderr, "[seek] first frame +%lldms\n",
                            static_cast<long long>(QDateTime::currentMSecsSinceEpoch() - g_seekReqMs));
                    fflush(stderr);
                    g_seekReqMs = 0;
                }
            }
        }
        if (got_picture) {
            sws_scale(img_convert_ctx,
                      (uint8_t const * const *) pFrame->data,
                      pFrame->linesize, 0, pCodecCtx->height, pFrameRGB->data,
                      pFrameRGB->linesize);
            //把这个 RGB 数据 用 QImage 加载
            QImage tmpImg((uchar
                           *)out_buffer_rgb,pCodecCtx->width,pCodecCtx->height,QImage::Format_RGB32);
            QImage image = tmpImg.copy(); //把图像复制一份 传递给界面显示
            is->m_player->SendGetOneImage(image); //调用激发信号的函数

        }
        av_free_packet(packet); //新版考虑使用 av_packet_unref() 函数来代替
    }
    if( !is->quit)
    {
        is->quit = true;
    }
    av_free(pFrame);
    av_free(pFrameRGB);
    av_free(out_buffer_rgb);
    is->videoThreadFinished = true;
    // 清屏
    QImage img; //把图像复制一份 传递给界面显示
    img.fill(Qt::black);
    is->m_player->SendGetOneImage(img); //调用激发信号的函数
    return 0;
}

void VideoPlayer::SendGetOneImage(QImage& img)
{
    emit SIG_getOneImage(img); //发送信号
}

//时间补偿函数--视频延时
double synchronize_video(VideoState *is, AVFrame *src_frame, double pts) {
    double frame_delay; // 缓存帧和帧之间的延迟
    if (pts != 0) {
        /* if we have pts, set video clock to it */
        // 如果当前帧有 PTS 时间戳，那么使用它来更新视频时钟
        is->video_clock = pts;
    } else {
        /* if we aren't given a pts, set it to the clock */
        // 如果没有 PTS 时间戳，则采用视频时钟作为当前时间
        pts = is->video_clock;
    }
    /* update the video clock */
    // 计算当前帧和上一帧之间的时钟差
    frame_delay = av_q2d(is->video_st->codec->time_base);
    /* if we are repeating a frame, adjust clock accordingly */
    // 如果当前帧是重复帧，需要根据重复数调整帧之间的时间差
    frame_delay += src_frame->repeat_pict * (frame_delay * 0.5);
    // 更新视频时钟
    is->video_clock += frame_delay;
    // 返回当前帧的 PTS 时间戳
    return pts;
}

// 预读窗口：原来音频 4MB / 视频 13MB，局域网下几秒就把整部短片读完，
// 读线程长时间停在 av_read_frame 里，seek 只能干等。
// 收小后读线程更多时间待在"可响应 seek"的轮询点，跳转明显跟手。
#define MAX_AUDIO_SIZE (1024*512)      // 512KB
#define MAX_VIDEO_SIZE (1024*1024*4)   // 4MB
//当队列里面的数据超过某个大小的时候 就暂停读取 防止一下子就把视频读完了，导致的空间分配不足

void VideoPlayer::  run()
{
    qDebug()<<"videoplayer::"<<__func__;
    //    QString path=QCoreApplication::applicationDirPath()+"/images/";
    //    //循环获取图片
    //    qDebug()<<path;
    //    for(int i=0;i<23;i++){
    //        QString tmp=QString("%1%2.png").arg(path).arg(i);
    //        Q_EMIT SIG_getOneImage(QImage(tmp));
    //        QThread::msleep(100);
    //    }
    //音频
    //添加音频需要的变量
    int audioStream = -1;//音频解码器需要的流的索引
    AVCodecContext *pAudioCodecCtx = NULL;//音频解码器信息指针
    AVCodec *pAudioCodec = NULL; //音频解码器
    //SDL
    SDL_AudioSpec wanted_spec; //SDL 音频设置
    SDL_AudioSpec spec ; //SDL 音频设置

    //视频
    int videoStream = -1;
    AVCodecContext *pCodecCtx ; //视频的解码器信息指针
    AVCodec *pCodec ; //视频解码器
    //AVFrame *pFrame, *pFrameRGB;// 用来存解码后的数据
    AVPacket *packet;//读取解码前的包
    //    int numBytes;//帧数据大小
    //    uint8_t * out_buffer;//存储转化为 RGB 格式数据的缓冲区
    //    struct SwsContext *img_convert_ctx;//YUV 转 RGB 的结构

    // 注意：清零会把 stop() 刚置位的 quit 一起抹掉（开播瞬间关窗就会丢停止信号，
    // 线程再也退不出来，只能在析构里 terminate）。所以先存后恢复。
    const int pendingQuit = m_quitDuringRun ? 1 : 0;
    m_quitDuringRun = false;
    memset ( &m_videoState , 0 , sizeof(VideoState) );
    m_videoState.quit = pendingQuit;
    m_videoState.volume = m_volume;
    m_phase.storeRelease(1);

    //使用这个函数完成编码器和解码器的初始化，只有初始化了编码器和解码器才能正常使用，否则会在
    //打开编解码器的时候失败。
    //2.分配 AVFormatContext
    //接着需要分配一个 AVFormatContext，FFMPEG 所有操作都要通过 AVFormatContext 来进行.
    //2.需要分配一个 AVFormatContext，FFMPEG 所有的操作都要通过这个 AVFormatContext 来进行 可
    //以理解为视频文件指针
    AVFormatContext *pFormatCtx = avformat_alloc_context();
    //3.打开视频文件并获取信息
    //接着调用打开视频文件
    //中文兼容
    std::string path = m_fileName.toStdString();
    const char* file_path = path.c_str();
    //打开视频文件
    //添加解决打开资源阻塞
    Runner input_runner = { 0 };
    pFormatCtx->interrupt_callback.callback = interrupt_callback;
    pFormatCtx->interrupt_callback.opaque = &input_runner;
    input_runner.lasttime = time(NULL);
    input_runner.connected = false;
    input_runner.quit = &m_videoState.quit;
    input_runner.seekFlag = &m_videoState.seek_req;
    input_runner.phase = &m_phase;
    //3. 打开视频文件
    // rw_timeout：给网络读设上限，避免卡死时读线程一直停在 av_read_frame。
    // 注意不能设太小：HLS 单个切片可能十几 MB，0.5 秒会被截断，
    // 表现为 "Error decoding the received TLS packet"（远程提前关连接）。
    // 10 秒对"卡住就退出"足够敏感，也不会误伤大分片。
    AVDictionary *openOpts = NULL;
    const QString scheme = QString::fromUtf8(file_path);
    const bool isNetwork = scheme.startsWith(QStringLiteral("http://"))
            || scheme.startsWith(QStringLiteral("https://"))
            || scheme.startsWith(QStringLiteral("rtmp"));

    // 自签证书：https 的 HLS 需要跳过校验（内网部署；换成正规证书后应删掉这行）
    if (scheme.startsWith(QStringLiteral("https://")))
        av_dict_set(&openOpts, "tls_verify", "0", 0);

    if (isNetwork)
    {
        av_dict_set(&openOpts, "rw_timeout", "10000000", 0);   // 10s
        av_dict_set(&openOpts, "timeout", "10000000", 0);
    }
    m_phase.storeRelease(2);          // 进入打开流阶段：中断回调在 <3 时不响应
    int res = avformat_open_input(&pFormatCtx, file_path, NULL, &openOpts);
    m_phase.storeRelease(3);          // 开流已返回，后续阶段恢复响应 quit/seek
    av_dict_free(&openOpts);
    if( res < 0 )
    {
        char errbuf[AV_ERROR_MAX_STRING_SIZE] = {0};
        av_strerror(res, errbuf, sizeof(errbuf));
        qWarning("[player] can't open file: %s (err=%d, url=%s)",
                 errbuf, res, qPrintable(QString::fromUtf8(file_path)));
        avformat_close_input(&pFormatCtx);
        //回收资源之后,在最后添加读取文件线程退出标志.
        m_videoState.readThreadFinished = true;
        //视频自动结束 置标志位
        m_playerState = PlayerState::Stop;
        stop(true);
        return;
    }else
    {
        input_runner.connected = true;
    }

    // 打开期间已经被要求停止：不等后续流程，直接收尾退出
    if (m_videoState.quit)
    {
        avformat_close_input(&pFormatCtx);
        m_videoState.readThreadFinished = true;
        m_playerState = PlayerState::Stop;
        Q_EMIT SIG_PlayerStateChanged(PlayerState::Stop);
        return;
    }

    //3.1 获取视频文件信息
    if (avformat_find_stream_info(pFormatCtx, NULL) < 0 || m_videoState.quit)
    {
        qDebug()<<"Could't find stream infomation.";
        avformat_close_input(&pFormatCtx);
        m_videoState.readThreadFinished = true;
        m_playerState = PlayerState::Stop;
        Q_EMIT SIG_PlayerStateChanged(PlayerState::Stop);
        return;
    }
    //4.查找文件中的视频流
    ///循环查找视频中包含的流信息，直到找到视频类型的流
    ///便将其记录下来 保存到 videoStream 变量中
    ///这里我们现在只处理视频流 音频流先不管他
    //4.读取视频流
    //    int i;
    //    for ( i = 0; i < pFormatCtx->nb_streams; i++) {
    //        if (pFormatCtx->streams[i]->codec->codec_type == AVMEDIA_TYPE_VIDEO)
    //        {
    //            videoStream = i;
    //        }
    //    }
    //查找音频视频流索引
    if (find_stream_index(pFormatCtx, &videoStream, &audioStream) == -1)
    {
        qDebug()<<"Couldn't find stream index" ;
        avformat_close_input(&pFormatCtx);
        m_videoState.readThreadFinished = true;
        m_playerState = PlayerState::Stop;
        Q_EMIT SIG_PlayerStateChanged(PlayerState::Stop);
        return;
    }
    m_videoState.pFormatCtx = pFormatCtx;
    m_videoState.videoStream = videoStream;
    m_videoState.audioStream = audioStream;
    m_videoState.m_player = this;
    Q_EMIT SIG_TotalTime( getTotalTime() );
    ///如果 videoStream 为-1 说明没有找到视频流
    packet = (AVPacket *) malloc(sizeof(AVPacket)); //分配一个 packet
    if(videoStream != -1)
    {
        //5.查找解码器
        //5.查找解码器
        pCodecCtx = pFormatCtx->streams[videoStream]->codec;
        pCodec = avcodec_find_decoder(pCodecCtx->codec_id);
        if (pCodec == NULL) {
            qDebug()<< "Codec not found." ;
            avformat_close_input(&pFormatCtx);
            m_videoState.readThreadFinished = true;
            m_playerState = PlayerState::Stop;
            Q_EMIT SIG_PlayerStateChanged(PlayerState::Stop);
            return;
        }
        //打开解码器
        if(avcodec_open2(pCodecCtx, pCodec, NULL) < 0) {
            qDebug()<< "Could not open codec." ;
            avformat_close_input(&pFormatCtx);
            m_videoState.readThreadFinished = true;
            m_playerState = PlayerState::Stop;
            Q_EMIT SIG_PlayerStateChanged(PlayerState::Stop);
            return;
        }
        // 实测崩溃：网络被打断时 find_stream_info 会打一行
        // "Could not find codec parameters ... unspecified size" 却仍返回 0，
        // 宽高为 0 / 像素格式 NONE 一路传到 sws_getContext，FFmpeg 直接断言 abort。
        if (pCodecCtx->width <= 0 || pCodecCtx->height <= 0
                || pCodecCtx->pix_fmt == AV_PIX_FMT_NONE)
        {
            qWarning("[player] 视频参数不完整(%dx%d, fmt=%d)，放弃播放",
                     pCodecCtx->width, pCodecCtx->height, int(pCodecCtx->pix_fmt));
            avcodec_close(pCodecCtx);
            avformat_close_input(&pFormatCtx);
            m_videoState.readThreadFinished = true;
            m_playerState = PlayerState::Stop;
            Q_EMIT SIG_PlayerStateChanged(PlayerState::Stop);
            return;
        }
        //视频流
        m_videoState.video_st = pFormatCtx->streams[ videoStream ];
        m_videoState.pCodecCtx = pCodecCtx;
        //视频同步队列
        m_videoState.videoq = new PacketQueue;
        packet_queue_init( m_videoState.videoq);
        //创建视频线程
        m_videoState.video_tid = SDL_CreateThread( video_thread ,"video_thread" ,
                                                   &m_videoState );

        int y_size = pCodecCtx->width * pCodecCtx->height;

        av_new_packet(packet, y_size); //分配 packet 的数据

    }
    if( audioStream != -1)
    {
        //音频
        pAudioCodecCtx = pFormatCtx->streams[audioStream]->codec;
        pAudioCodec = avcodec_find_decoder(pAudioCodecCtx ->codec_id);
        if (!pAudioCodec)
        {
            // 没有音频解码器/打不开音频设备时不要 return：视频线程已经起来了，
            // 直接 return 会把 readThreadFinished 留在 false、视频线程无人收尾。
            // 降级成无声视频继续播（audioStream=-1 让读循环直接丢弃音频包）。
            qWarning() << "[player] 音频解码器不可用，按无声继续播放";
            m_videoState.audioStream = -1;
            audioStream = -1;
        }
        else
        {
            avcodec_open2(pAudioCodecCtx, pAudioCodec, NULL);
            m_videoState.audio_st = pFormatCtx->streams[audioStream];
            m_videoState.pAudioCodecCtx = pAudioCodecCtx;
            //6.设置音频信息, 用来打开音频设备。
            SDL_LockAudio();
            wanted_spec.freq = pAudioCodecCtx->sample_rate;
            switch (pFormatCtx->streams[audioStream]->codec->sample_fmt)
            {
            case AV_SAMPLE_FMT_U8:
                wanted_spec.format = AUDIO_S8;
                break;
            case AV_SAMPLE_FMT_S16:
                wanted_spec.format = AUDIO_S16SYS;
                break;
            default:
                wanted_spec.format = AUDIO_S16SYS;
                break;
            };
            //设置音频信息, 用来打开音频设备。
            wanted_spec.freq = pAudioCodecCtx->sample_rate; //采样频率
            wanted_spec.format = AUDIO_S16SYS; //精度
            wanted_spec.channels = pAudioCodecCtx->channels; //通道数
            wanted_spec.silence = 0; //设置静音值
            wanted_spec.samples = SDL_AUDIO_BUFFER_SIZE; //采样点
            wanted_spec.callback = audio_callback;//回调函数
            wanted_spec.userdata = &m_videoState;///回调函数参数

            //7.打开音频设备（SDL2 失败返回 0，不是 -1）
            m_videoState.audioID = SDL_OpenAudioDevice( NULL ,0,&wanted_spec, &spec,0);
            if( m_videoState.audioID == 0 )
            {
                qWarning("[player] 音频设备打开失败: %s，按无声继续播放", SDL_GetError());
                m_videoState.audioStream = -1;
                audioStream = -1;
                SDL_UnlockAudio();
            }
            else
            {
                //设置参数，供解码时候用, swr_alloc_set_opts 的 in 部分参数
                switch (pFormatCtx->streams[audioStream]->codec->sample_fmt)
                {
                case AV_SAMPLE_FMT_U8:
                    m_videoState.out_frame.format = AV_SAMPLE_FMT_U8;
                    break;
                case AV_SAMPLE_FMT_S16:
                    m_videoState.out_frame.format = AV_SAMPLE_FMT_S16;
                    break;
                default:
                    m_videoState.out_frame.format = AV_SAMPLE_FMT_S16;
                    break;
                };
                m_videoState.out_frame.sample_rate = pAudioCodecCtx->sample_rate;
                m_videoState.out_frame.channel_layout =
                        av_get_default_channel_layout(pAudioCodecCtx->channels);
                m_videoState.out_frame.channels = pAudioCodecCtx->channels;
                m_videoState.audioq = new PacketQueue;
                //初始化队列
                packet_queue_init(m_videoState.audioq);
                m_videoState.audioFrame = av_frame_alloc();
                SDL_UnlockAudio();
                // SDL 播放声音 0 播放
                SDL_PauseAudioDevice(m_videoState.audioID,0);
            }
        }
    }
    //    int64_t start_time = av_gettime();
    //    int64_t pts = 0; //当前视频帧的 pts

    // 8.循环读取视频
    //8.循环读取视频帧, 转换为 RGB 格式, 抛出信号去控件显示
    int ret, got_picture;
    int DelayCount = 0;
    while(1)
    {
        if (qEnvironmentVariableIsSet("VP_QUEUE_DEBUG"))
        {
            static qint64 lastBeat = 0;
            const qint64 nowMs = QDateTime::currentMSecsSinceEpoch();
            if (nowMs - lastBeat > 1000)
            {
                lastBeat = nowMs;
                fprintf(stderr, "[readloop alive] seekReq=%d vq=%d aq=%d vqs=%d aqs=%d readFin=%d\n",
                        m_videoState.seek_req,
                        m_videoState.videoq ? m_videoState.videoq->nb_packets : -1,
                        m_videoState.audioq ? m_videoState.audioq->nb_packets : -1,
                        m_videoState.videoq ? int(m_videoState.videoq->size) : -1,
                        m_videoState.audioq ? int(m_videoState.audioq->size) : -1,
                        m_videoState.readFinished);
                fflush(stderr);
            }
        }
        if( m_videoState.quit ) break;
        if( m_videoState.isPause )
        {
            SDL_Delay(10);
            if (!m_videoState.seek_req)     // 暂停时也要允许跳转
                continue;
        }
        //这里做了个限制 当队列里面的数据超过某个大小的时候 就暂停读取 防止一下子就把视频读完了，导致的空间分配不足
        /* 这里 audioq.size 是指队列中的所有数据包带的音频数据的总量或者视频数据总量，并
        不是包的数量 */
        //这个值可以稍微写大一些
        // 队列满时先别继续读，但**不能把 seek 一起挡住**：
        // 之前这里无条件 continue，缓冲一满用户再点跳转就永远进不来，
        // 表现就是"点了半天才跳"/"根本不跳"。
        const bool buffersFull =
                (m_videoState.audioStream != -1 && m_videoState.audioq->size > MAX_AUDIO_SIZE) ||
                (m_videoState.videoStream != -1 && m_videoState.videoq->size > MAX_VIDEO_SIZE);
        if (buffersFull && !m_videoState.seek_req)
        {
            SDL_Delay(10);
            continue;
        }
        if( m_videoState.seek_req )
        {
            // 跳转标志位 seek_req --> 1 清除队列里的缓存 3s --> 3min 3s里面的数据 存在 队列和解码器
            // 3s 在解码器里面的数据和 3min的会合在一起 引起花屏 --> 解决方案 清理解码器缓存
            // 跳转只能到关键帧, 需要丢弃关键帧到目标时间之间的数据, 所以用 FLUSH_DATA 标志包清理解码器
            int stream_index = -1;
            int64_t seek_target = m_videoState.seek_pos;//微秒
            if (m_videoState.videoStream >= 0)
                stream_index = m_videoState.videoStream;
            else if (m_videoState.audioStream >= 0)
                stream_index = m_videoState.audioStream;
            AVRational aVRational = {1, AV_TIME_BASE};
            if (stream_index >= 0) {
                seek_target = av_rescale_q(seek_target, aVRational,
                                           pFormatCtx->streams[stream_index]->time_base); //跳转到的位置
            }
            if (qEnvironmentVariableIsSet("VP_SEEK_DEBUG"))
            {
                fprintf(stderr, "[seek] calling av_seek_frame target=%.2fs\n", seek_target / 1000000.0);
                fflush(stderr);
            }
            if (av_seek_frame(m_videoState.pFormatCtx, stream_index, seek_target,
                              AVSEEK_FLAG_BACKWARD) < 0) {
                fprintf(stderr, "%s: error while seeking\n", m_videoState.pFormatCtx->filename);
            } else {
                if (m_videoState.audioStream >= 0) {
                    AVPacket *packet = (AVPacket *) malloc(sizeof(AVPacket)); //分配一个packet
                    av_new_packet(packet, 10);
                    strcpy((char*)packet->data, FLUSH_DATA);
                    packet_queue_flush(m_videoState.audioq); //清除队列
                    packet_queue_put(m_videoState.audioq, packet); //往队列中存入用来清除的包
                }
                if (m_videoState.videoStream >= 0) {
                    AVPacket *packet = (AVPacket *) malloc(sizeof(AVPacket)); //分配一个packet
                    av_new_packet(packet, 10);
                    strcpy((char*)packet->data, FLUSH_DATA);
                    packet_queue_flush(m_videoState.videoq); //清除队列
                    packet_queue_put(m_videoState.videoq, packet); //往队列中存入用来清除的包
                    m_videoState.video_clock = 0; //考虑到向左快退 避免卡死
                }
            }
            if (g_seekReqMs > 0 && qEnvironmentVariableIsSet("VP_SEEK_DEBUG"))
            {
                fprintf(stderr, "[seek] applied +%lldms\n",
                        static_cast<long long>(QDateTime::currentMSecsSinceEpoch() - g_seekReqMs));
                fflush(stderr);
            }
            m_videoState.seek_req = 0;
            // 两个时钟都对齐到跳转点：只清 video_clock 会让视频帧等 audio_clock 追上来，
            // 向后跳时表现为"点一下要卡好几秒"
            m_videoState.audio_clock = m_videoState.seek_pos;
            m_videoState.seek_time = m_videoState.seek_pos ; //精确到微妙 seek_time 是用来做视频音频的时钟调整 --关键帧
            m_videoState.seek_flag_audio = 1; //在视频音频循环中 , 判断, AVPacket 是FLUSH_DATA 清空解码器缓存
            m_videoState.seek_flag_video = 1;
        }
        //可以看出 av_read_frame 读取的是一帧视频，并存入一个 AVPacket 的结构中
        if (av_read_frame(pFormatCtx, packet) < 0)
        {
            // 如果是 seek 打断的，这次读失败不算"流结束"，直接回去处理 seek
            if (m_videoState.seek_req)
            {
                DelayCount = 0;
                continue;
            }
            // 注意：HLS 的"循环流"（3 个分片播完就 EOF）在这里会不停返回 <0。
            // 旧逻辑只是 Delay 10ms 后 continue，300 次之后才置 readFinished 却仍不退出，
            // 结果每 10ms 重开一次播放列表，把 CPU 和网络打满，界面直接卡死。
            // 现在改成"连续取不到包就退避重试几次，仍失败则认作流结束并跳出"。
            DelayCount++;
            if (m_videoState.quit) break;
            // 阈值从 5 提到 40（约 2 秒）：seek 之后 demuxer 会连续返回几次错误
            // （PES packet size mismatch 之类），5 次就判"播放结束"会把正在跳转的视频误杀。
            if (DelayCount >= 40)
            {
                // 读到文件尾了：只置标志，**不能退出线程**，否则缓冲读完后
                // 用户再点跳转就没人处理了。
                m_videoState.readFinished = true;
                DelayCount = 0;
            }
            SDL_Delay(50);      // 待命轮询，等 seek 或 quit
            continue;
        }
        DelayCount = 0;
        if (m_videoState.readFinished)
            m_videoState.readFinished = false;    // 跳转后又读到数据，恢复播放

        if (qEnvironmentVariableIsSet("VP_QUEUE_DEBUG"))
        {
            static int pktCount = 0;
            if (++pktCount % 50 == 0)
            {
                fprintf(stderr, "[q] pkts=%d vq=%d aq=%d audioSt=%d audioID=%u seekReq=%d\n",
                        pktCount,
                        m_videoState.videoq ? m_videoState.videoq->nb_packets : -1,
                        m_videoState.audioq ? m_videoState.audioq->nb_packets : -1,
                        m_videoState.audioStream, unsigned(m_videoState.audioID),
                        m_videoState.seek_req);
                fflush(stderr);
            }
        }

        //生成图片
        if (packet->stream_index == m_videoState.videoStream)
        {
            packet_queue_put(m_videoState.videoq, packet);
        }
        else if ( packet->stream_index == m_videoState.audioStream)
        {
            packet_queue_put(m_videoState.audioq, packet);
        }
        else
        {
            av_free_packet(packet);
        }
    }
    //当退出循环时,等待音频和视频解码结束
    while( !m_videoState.quit)
    {
        SDL_Delay(100);
    }
    //回收空间
    if( m_videoState.videoStream != -1)
        packet_queue_flush( m_videoState.videoq);//队列回收
    if( m_videoState.audioStream != -1)
        packet_queue_flush( m_videoState.audioq); //队列回收
    while( m_videoState.videoStream != -1 && !m_videoState.videoThreadFinished )
    {
        SDL_Delay(10);
    }
    if( audioStream != -1 )
    {
        //回收空间
        avcodec_close(pAudioCodecCtx);
    }
    if( videoStream != -1 )
    {
        avcodec_close(pCodecCtx);
    }
    avformat_close_input(&pFormatCtx);
    av_free( m_videoState.audioFrame ) ;
    m_videoState.audioFrame = NULL;
    //回收资源之后,在最后添加读取文件线程退出标志.
    m_videoState.readThreadFinished = true;
    m_phase.storeRelease(4);
    //视频自动结束 置标志位
    m_playerState = PlayerState::Stop;
}

void VideoPlayer::setFileName(const QString &newFileName)
{
    if( m_playerState != PlayerState::Stop ) return;
    if (isRunning())
    {
        // 上一轮线程还没退干净（多为网络超时），这时 start() 会被 Qt 忽略，
        // 界面会停在"Playing"但一帧都没有。宁可明确失败也不要假装在播。
        qWarning("[player] 上一轮播放线程尚未退出，忽略本次开播请求");
        return;
    }
     m_fileName = newFileName;
     m_playerState = PlayerState::Playing;
     this->start();
}

void VideoPlayer::play()
{
    m_videoState.isPause = false;
    if( m_playerState != Pause) return;
    m_playerState = Playing;
}

void VideoPlayer::pause()
{
    m_videoState.isPause = true;
    if( m_playerState != Playing ) return;
    m_playerState = Pause;
}

void VideoPlayer::stop(bool isWait)
{
    // 区分两种 stop：
    //  1) 开播前 playMedia() 先停旧线程（此时 isRunning()==false）——不能把 quit 带进新一轮
    //  2) 关窗时线程正在跑（isRunning()==true）——run() 的 memset 不能抹掉这个退出请求
    if (isRunning())
        m_quitDuringRun = true;

    m_videoState.quit = 1;
    if (isWait && QThread::currentThread() != this && isRunning())
    {
        // 只等线程自己退出：quit 能立刻打断读循环；仍在开流阶段时靠 timeout 兜底。
        // 绝不 terminate()：强杀时线程可能正持有堆/SDL/FFmpeg 的锁，
        // 且 Qt 会把线程状态直接抹掉，后续回调都在不完整的状态上跑。
        if (!wait(4000))
            qWarning("[player] 线程 4 秒内未结束（不再强杀，由调用方延迟销毁）");
    }
    //关闭SDL 音频设备
    if (m_videoState.audioID != 0)
    {
        SDL_LockAudio();
        SDL_PauseAudioDevice(m_videoState.audioID,1);//停止播放,即停止音频回调函数
        SDL_CloseAudioDevice( m_videoState.audioID );
        SDL_UnlockAudio();
        m_videoState.audioID = 0;
    }
    m_playerState = PlayerState::Stop;
    Q_EMIT SIG_PlayerStateChanged(PlayerState::Stop);
}

PlayerState VideoPlayer::playerstate() const
{
    return m_playerState;
}

//获取当前时间
double VideoPlayer::getCurrentTime()
{
    return m_videoState.audio_clock;
}


//获取总时间
int64_t VideoPlayer::getTotalTime()
{
    if( m_videoState.pFormatCtx )
        return m_videoState.pFormatCtx->duration;
    return -1;
}

//跳转
void VideoPlayer::seek(int64_t pos) //精确到微秒
{
    if(!m_videoState.seek_req)
    {
        m_videoState.seek_pos = pos;
        m_videoState.seek_req = 1;
        g_seekReqMs = QDateTime::currentMSecsSinceEpoch();
        if (qEnvironmentVariableIsSet("VP_SEEK_DEBUG"))
        {
            fprintf(stderr, "[seek] request %.2fs\n", pos / 1000000.0);
            fflush(stderr);
        }
    }
}

//设置音量
void VideoPlayer::setVolume(int volume)
{
    m_volume = volume;
    if( m_videoState.pFormatCtx )
        m_videoState.volume = volume;
}

//13.回调函数中将从队列中取数据, 解码后填充到播放缓冲区.
void audio_callback(void *userdata, Uint8 *stream, int len)
{
    // AVCodecContext *pcodec_ctx = (AVCodecContext *) userdata;
    VideoState * is = (VideoState *) userdata;
    int len1, audio_data_size;
    memset( stream , 0 , len);
    if( is->isPause ) return;
    // static uint8_t audio_buf[(AVCODEC_MAX_AUDIO_FRAME_SIZE * 3) / 2];
    // static unsigned int audio_buf_size = 0;
    // static unsigned int audio_buf_index = 0;
    /* len 是由 SDL 传入的 SDL 缓冲区的大小，如果这个缓冲未满，我们就一直往里填充数据 */
    /* audio_buf_index 和 audio_buf_size 标示我们自己用来放置解码出来的数据的缓冲区，*/
    /* 这些数据待 copy 到 SDL 缓冲区， 当 audio_buf_index >= audio_buf_size 的时候意味着我*/
    /* 们的缓冲为空，没有数据可供 copy，这时候需要调用 audio_decode_frame 来解码出更
/* 多的桢数据 */
    while (len > 0)
    {
        if (is->audio_buf_index >= is->audio_buf_size) {
            audio_data_size = audio_decode_frame( is ,
                                                  is->audio_buf,sizeof(is->audio_buf));
            /* audio_data_size < 0 标示没能解码出数据，我们默认播放静音 */
            if (audio_data_size < 0) {
                /* silence */
                is->audio_buf_size = 1024;
                /* 清零，静音 */
                memset(is->audio_buf, 0, is->audio_buf_size);
            } else {
                is->audio_buf_size = audio_data_size;
            }
            is->audio_buf_index = 0;
        }
        /* 查看 stream 可用空间，决定一次 copy 多少数据，剩下的下次继续 copy */
        len1 = is->audio_buf_size - is->audio_buf_index;
        if (len1 > len) {
            len1 = len;
        }
        memset( stream , 0 , len1);
        //混音函数 sdl 2.0 版本使用该函数 替换 SDL_MixAudio
        SDL_MixAudioFormat(stream, (uint8_t *) is->audio_buf + is->audio_buf_index,
                           AUDIO_S16SYS,len1,is->volume);
        len -= len1;
        stream += len1;
        is->audio_buf_index += len1;
    }
}
//音频解码函数.
//对于音频来说，一个 packet 里面，可能含有多帧(frame)数据。
//解码音频帧函数
int audio_decode_frame(VideoState *is, uint8_t *audio_buf, int buf_size)
{
    AVPacket pkt;
    uint8_t *audio_pkt_data = NULL;
    int audio_pkt_size = 0;
    int len1, data_size;
    int sampleSize = 0;
    AVCodecContext *aCodecCtx = is->pAudioCodecCtx;
    AVFrame *audioFrame = is->audioFrame/*av_frame_alloc()*/;
    PacketQueue *audioq = is->audioq;
    AVFrame wanted_frame = is->out_frame;
    if( !aCodecCtx|| !audioFrame ||!audioq) return -1;
    /*static*/ struct SwrContext *swr_ctx = NULL;
    int convert_len;
    int n = 0;
    for(;;)
    {
        if( is->quit ) return -1;
        if( !audioq ) return -1;
        if( is->isPause )
        {
            SDL_Delay(10);
            continue;
        }
        if(packet_queue_get(audioq, &pkt, 0) <= 0) //一定注意
        {
            if( is->readFinished && is->audioq->nb_packets == 0 )
                is->quit = true;
            return -1;
        }
        //收到这个数据 说明刚刚执行过跳转 现在需要把解码器的数据 清除一下
        if(strcmp((char*)pkt.data,FLUSH_DATA) == 0)
        {
            avcodec_flush_buffers(is->audio_st->codec);
            av_free_packet(&pkt);
            continue;
        }
        audio_pkt_data = pkt.data;
        audio_pkt_size = pkt.size;
        while(audio_pkt_size > 0)
        {
            if( is->quit ) return -1;
            int got_picture;
            memset(audioFrame, 0, sizeof(AVFrame));
            int ret =avcodec_decode_audio4( aCodecCtx, audioFrame, &got_picture, &pkt);
            if( ret < 0 ) {
                printf("Error in decoding audio frame.\n");
                exit(0);
            }
            //一帧一个声道读取数据字节数是 nb_samples , channels 为声道数 2 表示 16 位
            //2 个字节
            //data_size = audioFrame->nb_samples * wanted_frame.channels * 2;
            switch( is->out_frame.format )
            {
            case AV_SAMPLE_FMT_U8:
                data_size = audioFrame->nb_samples * is->out_frame.channels * 1;
                break;
            case AV_SAMPLE_FMT_S16:
                data_size = audioFrame->nb_samples * is->out_frame.channels * 2;
                break;
            default:
                data_size = audioFrame->nb_samples * is->out_frame.channels * 2;
                break;
            }
            //计算音频时钟
            if( pkt.pts != AV_NOPTS_VALUE)
            {
                is->audio_clock = pkt.pts *av_q2d( is->audio_st->time_base )*1000000 ;
                //取音频时钟
            }else
            {
                is->audio_clock = (*(uint64_t *)
                                   audioFrame->opaque)*av_q2d( is->audio_st->time_base )*1000000 ;
            }

            //跳转到关键帧,跳过一些帧
            if( is->seek_flag_audio)
            {
                if( is ->audio_clock < is->seek_time) //没有到目的时间
                {
                    break;
                }
                else
                {
                    is->seek_flag_audio = 0 ;
                }
            }

            if( got_picture )
            {
                swr_ctx = swr_alloc_set_opts(NULL, wanted_frame.channel_layout,

                                             (AVSampleFormat)wanted_frame.format,wanted_frame.sample_rate,

                                             audioFrame->channel_layout,(AVSampleFormat)audioFrame->format,
                                             audioFrame->sample_rate, 0, NULL);
                //初始化
                if (swr_ctx == NULL || swr_init(swr_ctx) < 0)
                {
                    printf("swr_init error\n");
                    break;
                }
                convert_len = swr_convert(swr_ctx, &audio_buf,
                                          AVCODEC_MAX_AUDIO_FRAME_SIZE,
                                          (const uint8_t **)audioFrame->data,
                                          audioFrame->nb_samples);
                swr_free( &swr_ctx );
            }
            audio_pkt_size -= ret;
            if (audioFrame->nb_samples <= 0)
            {
                continue;
            }
            av_free_packet(&pkt); //新版考虑使用 av_packet_unref() 函数来代替
            return data_size ;
        }
        av_free_packet(&pkt); //新版考虑使用 av_packet_unref() 函数来代替
    }
}
//查找数据流函数
int find_stream_index(AVFormatContext *pformat_ctx, int *video_stream, int
                      *audio_stream)
{
    assert(video_stream != NULL || audio_stream != NULL);
    int i = 0;
    int audio_index = -1;
    int video_index = -1;
    for (i = 0; i < pformat_ctx->nb_streams; i++)
    {
        if (pformat_ctx->streams[i]->codec->codec_type == AVMEDIA_TYPE_VIDEO)
        {
            video_index = i;
        }
        if (pformat_ctx->streams[i]->codec->codec_type == AVMEDIA_TYPE_AUDIO)
        {
            audio_index = i;
        }
    }
    //注意以下两个判断有可能返回-1.
    if (video_stream == NULL)
    {
        *audio_stream = audio_index;
        return *audio_stream;
    }
    if (audio_stream == NULL)
    {
        *video_stream = video_index;
        return *video_stream;
    }
    *video_stream = video_index;
    *audio_stream = audio_index;
    return 0;
}
