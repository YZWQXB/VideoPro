// 音视频交织推流的无界面验证程序:
// 用合成帧代替真实采集, 喂给 SaveVideoFileThread, 输出到 flv 文件,
// 再用 ffprobe 检查是否同时有 h264 与 aac, 以及音视频时长是否对齐.

#include <QCoreApplication>
#include <QTimer>
#include <QDebug>
#include <QElapsedTimer>

#include <cmath>
#include <cstdlib>
#include <cstring>

#include "common.h"
#include "savevideofilethread.h"

static const int kSeconds = 3;
static const int kVideoIntervalMs = 1000 / FRAME_RATE;   // 66ms
static const int kAudioIntervalMs = AUDIO_INTERVAL_MS;   // 20ms

static int g_videoFrames = 0;
static int g_audioFrames = 0;

int main(int argc, char *argv[])
{
    QCoreApplication app(argc, argv);

    const QString target = argc > 1 ? QString::fromLocal8Bit(argv[1])
                                    : QStringLiteral("avsync_test.flv");

    SaveVideoFileThread pusher;
    QObject::connect(&pusher, &SaveVideoFileThread::SIG_recordStarted,
                     [](QString url) { fprintf(stderr, "[test] started\n"); });
    QObject::connect(&pusher, &SaveVideoFileThread::SIG_recordError,
                     [](QString msg) { fprintf(stderr, "[test] error: %s\n", qPrintable(msg)); });

    STRU_AV_FORMAT format;
    format.fileName = target;
    format.width = VIDEO_WIDTH;
    format.height = VIDEO_HEIGHT;
    format.frameRate = FRAME_RATE;
    format.isContainVideo = true;
    // 第二个参数传 noaudio 可以验证"只推视频"的分支
    format.isContainAudio = !(argc > 2 && QString::fromLocal8Bit(argv[2]) == QStringLiteral("noaudio"));

    // ---- 视频: 每 66ms 送一帧 YUV420P(亮度条随时间滚动) ----
    QTimer videoTimer;
    QObject::connect(&videoTimer, &QTimer::timeout, [&pusher]() {
        const int frameSize = VIDEO_WIDTH * VIDEO_HEIGHT * 3 / 2;
        uint8_t *buf = static_cast<uint8_t *>(av_malloc(frameSize));
        if (!buf)
            return;

        uint8_t *y = buf;
        uint8_t *u = buf + VIDEO_WIDTH * VIDEO_HEIGHT;
        uint8_t *v = u + VIDEO_WIDTH * VIDEO_HEIGHT / 4;

        const int shift = g_videoFrames * 8;
        for (int row = 0; row < VIDEO_HEIGHT; ++row)
        {
            for (int col = 0; col < VIDEO_WIDTH; ++col)
                y[row * VIDEO_WIDTH + col] = static_cast<uint8_t>((col + shift) & 0xFF);
        }
        memset(u, 128, VIDEO_WIDTH * VIDEO_HEIGHT / 4);
        memset(v, 128, VIDEO_WIDTH * VIDEO_HEIGHT / 4);

        ++g_videoFrames;
        pusher.slot_writeVideoFrame(buf, frameSize);
    });
    videoTimer.start(kVideoIntervalMs);

    // ---- 音频: 每 20ms 送一帧 1024 采样点的 FLTP 正弦波 ----
    QTimer audioTimer;
    QElapsedTimer clock;
    clock.start();
    QObject::connect(&audioTimer, &QTimer::timeout, [&pusher, &clock]() {
        uint8_t *buf = static_cast<uint8_t *>(malloc(AUDIO_FLTP_FRAME_BYTES));
        if (!buf)
            return;
        memset(buf, 0, AUDIO_FLTP_FRAME_BYTES);

        float *left = reinterpret_cast<float *>(buf);
        float *right = reinterpret_cast<float *>(buf + AAC_FRAME_SAMPLES * 4);

        const double base = clock.elapsed() / 1000.0;
        for (int i = 0; i < AAC_FRAME_SAMPLES; ++i)
        {
            const double t = base + static_cast<double>(i) / AUDIO_SAMPLE_RATE;
            float sample = static_cast<float>(0.2 * sin(2.0 * M_PI * 440.0 * t));
            left[i] = sample;
            right[i] = sample;
        }

        ++g_audioFrames;
        pusher.slot_writeAudioFrameData(buf, AUDIO_FLTP_FRAME_BYTES);
    });
    if (format.isContainAudio)
        audioTimer.start(kAudioIntervalMs);

    // ---- 到点收尾 ----
    QTimer stopTimer;
    QObject::connect(&stopTimer, &QTimer::timeout, [&]() {
        videoTimer.stop();
        audioTimer.stop();
        fprintf(stderr, "[test] stopped v=%d a=%d\n", g_videoFrames, g_audioFrames);
        pusher.slot_closeRecord();
        app.quit();
    });
    stopTimer.setSingleShot(true);
    stopTimer.start(kSeconds * 1000);

    pusher.slot_setInfo(format);

    return app.exec();
}
