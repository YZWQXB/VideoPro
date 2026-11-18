#ifndef COMMON_H
#define COMMON_H

// ======================= FFmpeg 公共头文件 =======================
extern "C"
{
#include "libavcodec/avcodec.h"
#include "libavformat/avformat.h"
#include "libavutil/pixfmt.h"
#include "libavutil/imgutils.h"
#include "libavutil/opt.h"
#include "libswscale/swscale.h"
#include "libswresample/swresample.h"
#include "libavdevice/avdevice.h"
#include "libavutil/time.h"
}

// ======================= Qt =======================
#include <QDebug>
#include <QMessageBox>
#include <QString>
#include <QImage>

// ======================= OpenCV 头文件 =======================
// 库文件位于工程同级的 res/opencv 目录, 路径在 recordvideo.pro 中配置
#include "opencv2/core/core.hpp"
#include "opencv2/imgproc/imgproc.hpp"
#include "opencv2/videoio/videoio.hpp"

// 采集帧率
#define FRAME_RATE (15)
// 直播输出分辨率(必须是偶数)
#define VIDEO_WIDTH (1280)
#define VIDEO_HEIGHT (720)
// 画中画小窗尺寸
#define PIC_IN_PIC_WIDTH (320)
#define PIC_IN_PIC_HEIGHT (240)
// 视频码率
#define _DEF_VIDEO_BITRATE_RATE (1500000)
// 编码器的像素格式
#define STREAM_PIX_FMT AV_PIX_FMT_YUV420P

// ======================= 音频采集/编码参数 (PDF 7-2) =======================
// 采样率
#define AUDIO_SAMPLE_RATE (44100)
// 声道数
#define AUDIO_CHANNEL_COUNT (2)
// 定时器采样间隔(ms)
//   aac 一帧 1024 个采样点, 44.1kHz 下 1024/44.1 ≈ 23.2ms, 取 20ms 稍快一点,
//   靠下面的整帧切分保证每次投递的一定是完整的 1024 个采样点
#define AUDIO_INTERVAL_MS (20)
// AAC 每帧固定的采样点数
#define AAC_FRAME_SAMPLES (1024)
// 采集端一帧 PCM 的字节数: 1024 * 2 声道 * 2 字节(s16) = 4096
#define AUDIO_PCM_FRAME_BYTES (AAC_FRAME_SAMPLES * AUDIO_CHANNEL_COUNT * 2)
// 编码端一帧 FLTP 的字节数: 1024 * 2 声道 * 4 字节(float) = 8192
//   fltp 是平面模式, 内存布局为 LLLLLLLL...RRRRRRRR
#define AUDIO_FLTP_FRAME_BYTES (AAC_FRAME_SAMPLES * AUDIO_CHANNEL_COUNT * 4)
// 音频码率
#define AUDIO_BIT_RATE (64000)

#endif // COMMON_H
