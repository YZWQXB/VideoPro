// 音频采集验证: 打开默认录音设备 1.5 秒, 统计投递帧数与电平峰值.
// 帧数 > 0 说明 QAudioInput -> swr -> FLTP 这条链路是通的;
// 峰值 > 0 说明确实采到了声音(麦克风静音或没有设备时会是 0).

#include <QCoreApplication>
#include <QTimer>
#include <QDebug>

#include <cmath>
#include <cstdlib>

#include "audio_read.h"

static int g_frames = 0;
static float g_peak = 0.0f;

int main(int argc, char *argv[])
{
    QCoreApplication app(argc, argv);

    Audio_Read reader;
    QObject::connect(&reader, &Audio_Read::SIG_sendAudioFrameData,
                     [](uint8_t *buffer, int size) {
        ++g_frames;

        // 前一半是左声道, 后一半是右声道, 都是 float
        const int samples = size / static_cast<int>(sizeof(float));
        const float *data = reinterpret_cast<const float *>(buffer);
        for (int i = 0; i < samples; ++i)
        {
            const float v = fabsf(data[i]);
            if (v > g_peak)
                g_peak = v;
        }

        free(buffer);
    });

    reader.slot_openAudio();
    fprintf(stderr, "[audio] open=%d err=%s\n", static_cast<int>(reader.isOpen()),
            qPrintable(reader.lastError()));

    QTimer::singleShot(1500, [&app]() { app.quit(); });
    app.exec();

    const double seconds = g_frames * 1024.0 / AUDIO_SAMPLE_RATE;
    fprintf(stderr, "[audio] frames=%d 约 %.2f 秒 峰值=%.4f\n", g_frames, seconds, g_peak);

    reader.slot_closeAudio();
    return 0;
}
