#ifndef AUDIO_READ_H
#define AUDIO_READ_H

#include <QObject>
#include <QByteArray>
#include <QTimer>
#include <QString>
#include <QAudioFormat>

#include "common.h"

class QAudioInput;
class QIODevice;

/**
 * @brief 音频采集(PDF 7-2 的 Audio_Read)
 *
 * 采集方式: QAudioInput + QTimer 定时轮询, 每 20ms 把设备缓冲读成 PCM(s16 双声道),
 * 凑满 1024 个采样点(4096 字节)后用 swr_convert 转成 AAC 编码要求的 FLTP 平面格式,
 * 再以 SIG_sendAudioFrameData 投递给编码推流线程.
 *
 * 与 PDF 代码的差异(已修正的两处):
 *  1. 采样类型用 SignedInt 而不是 UnSignedInt —— 16 位 PCM 是补码, 用无符号解析出来是噪声;
 *  2. 输出直接写进一块连续内存(out[0]=buf, out[1]=buf+4096), 得到 LLLL...RRRR 布局,
 *     省掉 PDF 里"三个缓冲区 + 逐帧 memcpy"的搬运, 也避免对 malloc 的内存用 delete[] 释放.
 */
class Audio_Read : public QObject
{
    Q_OBJECT

public:
    explicit Audio_Read(QObject *parent = nullptr);
    ~Audio_Read() override;

    bool isOpen() const;
    /// 指定录音设备(设备名), 为空则用系统默认设备
    void setDeviceName(const QString &name);
    QString deviceName() const;
    /// 最近一次失败原因, 供界面提示
    QString lastError() const;

    /// 静音：仍然按节奏投递静音帧，保证封装器的音画时间轴不断（否则会卡流）
    void setMuted(bool muted);
    bool isMuted() const { return m_muted; }

signals:
    /// 一帧 FLTP 数据(8192 字节), 接收方负责释放
    void SIG_sendAudioFrameData(uint8_t *buffer, int buffer_size);
    /// 每帧 PCM 的峰值电平：level 0..100（-60dB→0dB 线性映射），voiced 表示是否有人声
    void SIG_levelChanged(int level, bool voiced);

public slots:
    void slot_openAudio();   // 开始采集
    void slot_closeAudio();  // 停止采集(释放设备)
    void slot_readMore();    // 定时把设备缓冲读空并切帧投递
    void UnInit();           // 回收

private:
    bool openSwr();                                   // 建立 s16 -> fltp 的重采样上下文
    void closeSwr();
    AVSampleFormat inputSampleFormat() const;         // 采集格式对应的 ffmpeg 采样格式
    void emitOneFrame(const uint8_t *pcm, int samples); // 一帧 PCM -> 一帧 FLTP 并投递

    QAudioInput *m_audioIn;   // Qt 音频采集对象
    QIODevice *m_ioDevice;    // 采集数据的读出口
    QAudioFormat m_format;    // 实际生效的采集格式
    QTimer m_timer;           // 采集定时器
    SwrContext *m_swr;        // s16 -> fltp 重采样
    QByteArray m_pending;     // 还没凑满一帧的 PCM
    QString m_deviceName;     // 设备名
    QString m_lastError;      // 失败原因
    bool    m_muted = false;  // 静音（仍出静音帧）
};

#endif // AUDIO_READ_H
