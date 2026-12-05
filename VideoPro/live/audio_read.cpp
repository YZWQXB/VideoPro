#include "audio_read.h"

#include <cmath>

#include <QAudioInput>
#include <QAudioDeviceInfo>
#include <QIODevice>
#include <QDebug>

#include <cstdlib>
#include <cstring>

namespace {

// 按设备名找录音设备(找不到就退回系统默认设备)
QAudioDeviceInfo inputDeviceByName(const QString &name)
{
    const QList<QAudioDeviceInfo> devices =
            QAudioDeviceInfo::availableDevices(QAudio::AudioInput);

    for (int i = 0; i < devices.size(); ++i)
    {
        if (devices.at(i).deviceName() == name)
            return devices.at(i);
    }

    return QAudioDeviceInfo::defaultInputDevice();
}

} // namespace

Audio_Read::Audio_Read(QObject *parent)
    : QObject(parent)
    , m_audioIn(nullptr)
    , m_ioDevice(nullptr)
    , m_swr(nullptr)
{
    // ---- 声卡采集格式: 44.1kHz / 双声道 / 16 位 / 小端 ----
    m_format.setSampleRate(AUDIO_SAMPLE_RATE);
    m_format.setChannelCount(AUDIO_CHANNEL_COUNT);
    m_format.setSampleSize(16);
    m_format.setCodec(QStringLiteral("audio/pcm"));
    m_format.setByteOrder(QAudioFormat::LittleEndian);
    // PDF 里写的是 UnSignedInt, 但 16 位 PCM 是有符号补码, 用无符号解析出来是噪声,
    // 这里用 SignedInt, 与 swr 的 AV_SAMPLE_FMT_S16 对应
    m_format.setSampleType(QAudioFormat::SignedInt);

    connect(&m_timer, SIGNAL(timeout()), this, SLOT(slot_readMore()));
}

Audio_Read::~Audio_Read()
{
    UnInit();
}

bool Audio_Read::isOpen() const
{
    return m_audioIn != nullptr && m_ioDevice != nullptr;
}

void Audio_Read::setDeviceName(const QString &name)
{
    m_deviceName = name;
}

QString Audio_Read::deviceName() const
{
    return m_deviceName;
}

QString Audio_Read::lastError() const
{
    return m_lastError;
}

// ==================== 开始采集 ====================
void Audio_Read::slot_openAudio()
{
    if (isOpen())
        return;

    m_lastError.clear();

    const QAudioDeviceInfo info = inputDeviceByName(m_deviceName);
    if (info.isNull())
    {
        m_lastError = QStringLiteral("未找到可用的录音设备");
        return;
    }

    // 设备不支持 44.1kHz/双声道/s16 时退到最接近的格式, 由 swr 再转回编码要求的格式
    if (!info.isFormatSupported(m_format))
    {
        const QAudioFormat nearest = info.nearestFormat(m_format);
        qWarning() << "音频设备不支持 " << m_format.sampleRate() << m_format.channelCount()
                   << m_format.sampleSize() << "bit, 改用 "
                   << nearest.sampleRate() << nearest.channelCount()
                   << nearest.sampleSize() << "bit";
        m_format = nearest;
    }

    m_audioIn = new QAudioInput(info, m_format, this);
    // 留约 160ms 余量, 定时器抖动时不会因为设备缓冲被覆盖而丢数据
    m_audioIn->setBufferSize(AUDIO_PCM_FRAME_BYTES * 8);
    m_ioDevice = m_audioIn->start();
    if (m_ioDevice == nullptr)
    {
        m_lastError = QStringLiteral("打开录音设备失败");
        delete m_audioIn;
        m_audioIn = nullptr;
        return;
    }

    if (!openSwr())
    {
        m_lastError = QStringLiteral("初始化音频重采样失败");
        m_audioIn->stop();
        delete m_audioIn;
        m_audioIn = nullptr;
        m_ioDevice = nullptr;
        return;
    }

    m_pending.clear();
    m_timer.start(AUDIO_INTERVAL_MS);

    qDebug() << "音频采集已开启:" << info.deviceName()
             << m_format.sampleRate() << "Hz" << m_format.channelCount() << "ch";
}

// ==================== 停止采集 ====================
void Audio_Read::slot_closeAudio()
{
    m_timer.stop();
    m_pending.clear();
    closeSwr();

    if (m_audioIn != nullptr)
    {
        m_audioIn->stop();
        delete m_audioIn;
        m_audioIn = nullptr;
    }
    m_ioDevice = nullptr;
}

void Audio_Read::UnInit()
{
    slot_closeAudio();
}

// ==================== 定时把设备缓冲读空并切帧 ====================
void Audio_Read::setMuted(bool muted)
{
    m_muted = muted;
}

void Audio_Read::slot_readMore()
{
    if (!isOpen())
        return;

    // 设备里有多少读多少: 这次不读走, 后面就被新数据覆盖了
    const qint64 ready = m_audioIn->bytesReady();
    if (ready > 0)
    {
        const QByteArray chunk = m_ioDevice->read(ready);
        if (!chunk.isEmpty())
            m_pending.append(chunk);
    }

    const int bytesPerSample = m_format.sampleSize() / 8;
    const int frameBytes = AAC_FRAME_SAMPLES * m_format.channelCount() * bytesPerSample;
    if (frameBytes <= 0)
        return;

    // 只按完整的 1024 个采样点投递, 零头留在 m_pending 里等下一次
    while (m_pending.size() >= frameBytes)
    {
        if (m_muted)
        {
            // 静音：投递等长的零数据而不是"什么都不发"。
            // 不发会导致编码器音频时间轴停住，封装器等音频、整个直播卡住。
            const QByteArray silence(frameBytes, '\0');
            emitOneFrame(reinterpret_cast<const uint8_t *>(silence.constData()),
                         AAC_FRAME_SAMPLES);
        }
        else
        {
            emitOneFrame(reinterpret_cast<const uint8_t *>(m_pending.constData()),
                         AAC_FRAME_SAMPLES);
        }
        m_pending.remove(0, frameBytes);
    }

    // 设备异常时避免无限堆积
    if (m_pending.size() > frameBytes * 50)
        m_pending.clear();
}

// ==================== 一帧 PCM -> 一帧 FLTP ====================
void Audio_Read::emitOneFrame(const uint8_t *pcm, int samples)
{
    if (m_swr == nullptr)
        return;

    uint8_t *buffer = static_cast<uint8_t *>(malloc(AUDIO_FLTP_FRAME_BYTES));
    if (buffer == nullptr)
        return;
    // 先清零: 重采样出来的采样点不足 1024 时, 剩下的部分保持静音
    memset(buffer, 0, AUDIO_FLTP_FRAME_BYTES);

    // 平面格式直接写进一块连续内存: 前一半左声道, 后一半右声道
    uint8_t *out[2] = { buffer, buffer + AAC_FRAME_SAMPLES * 4 };
    const uint8_t *in[1] = { pcm };

    const int converted = swr_convert(m_swr, out, AAC_FRAME_SAMPLES, in, samples);
    if (converted < 0)
    {
        qWarning() << "swr_convert 失败:" << converted;
    }

    // 顺手算一次电平：主播要靠这个进度条确认"到底有没有声音"
    {
        const float *left  = reinterpret_cast<const float *>(out[0]);
        const float *right = reinterpret_cast<const float *>(out[1]);
        float peak = 0.0f;
        for (int i = 0; i < AAC_FRAME_SAMPLES; ++i)
        {
            peak = qMax(peak, qAbs(left[i]));
            peak = qMax(peak, qAbs(right[i]));
        }
        // -60dB..0dB 映射到 0..100；低于 -66dB 认为静音
        const int level = peak <= 0.0005f
                ? 0
                : qBound(0, int((20.0f * std::log10(peak) + 60.0f) / 60.0f * 100.0f), 100);
        if (qEnvironmentVariableIsSet("VP_AUDIO_DEBUG"))
        {
            static int n = 0;
            if (++n % 40 == 1)
            {
                fprintf(stderr, "[audio] peak=%.6f level=%d\n", peak, level);
                fflush(stderr);
            }
        }
        Q_EMIT SIG_levelChanged(level, peak > 0.0005f);
    }

    // 交给编码线程, 由接收方释放
    Q_EMIT SIG_sendAudioFrameData(buffer, AUDIO_FLTP_FRAME_BYTES);
}

// ==================== 重采样上下文: s16 交织 -> fltp 平面 ====================
bool Audio_Read::openSwr()
{
    closeSwr();

    const int inChannels = m_format.channelCount();
    const qint64 inLayout = av_get_default_channel_layout(inChannels);

    m_swr = swr_alloc_set_opts(nullptr,
                               AV_CH_LAYOUT_STEREO, AV_SAMPLE_FMT_FLTP, AUDIO_SAMPLE_RATE,
                               inLayout, inputSampleFormat(), m_format.sampleRate(),
                               0, nullptr);

    if (m_swr == nullptr || swr_init(m_swr) < 0)
    {
        closeSwr();
        return false;
    }

    return true;
}

void Audio_Read::closeSwr()
{
    if (m_swr != nullptr)
    {
        swr_free(&m_swr);
        m_swr = nullptr;
    }
}

AVSampleFormat Audio_Read::inputSampleFormat() const
{
    switch (m_format.sampleSize())
    {
    case 8:
        return AV_SAMPLE_FMT_U8;
    case 32:
        return AV_SAMPLE_FMT_S32;
    default:
        return AV_SAMPLE_FMT_S16;
    }
}
