#ifndef LIVEWINDOW_H
#define LIVEWINDOW_H

#include <QWidget>
#include <QImage>
#include <QTimer>
#include <QElapsedTimer>

class QProgressBar;
class QLabel;

class PicInPic_Read;
class SaveVideoFileThread;
class CameraWindow;
class Audio_Read;

QT_BEGIN_NAMESPACE
namespace Ui { class LiveWindow; }
QT_END_NAMESPACE

/**
 * @brief 直播主界面(控制台)
 *
 * 职责边界: 只做编排 —— 把 PDF 中的采集类(PicInPic_Read)、编码推流线程
 * (SaveVideoFileThread)、显示控件(MyOpenGLWidget)组装起来, 维护开播状态.
 *
 * 画面关系:
 *   预览区显示的就是推流内容: 桌面铺底(勾选"桌面"), 开播后叠加摄像头小窗(画中画)
 *   摄像头原始画面单独送到独立摄像头窗口(初始化在屏幕左上角)
 */
class LiveWindow : public QWidget
{
    Q_OBJECT

public:
    explicit LiveWindow(QWidget *parent = nullptr);
    ~LiveWindow() override;

    /// 外部指定推流地址（主界面按「设置」里的服务器地址生成），会同时写进"上次地址"
    void setStreamUrl(const QString &url);
    /// 当前是否在推流
    bool isLiving() const { return m_living; }

signals:
    /// 开播状态变化，供主界面状态栏显示
    void SIG_liveStateChanged(bool living, const QString &stateText);

protected:
    void closeEvent(QCloseEvent *event) override;

private slots:
    void slot_videoFrame(QImage img);   // 直播画面(桌面 / 画中画)
    void slot_cameraFrame(QImage img);  // 摄像头画面

    void on_pb_start_clicked();   // 开始
    /// 推流写入看门狗（静默断网时靠它发现链路已断）
    void checkStreamAlive();
    /// 安排一次重连尝试（带退避；线程没停住会自行重排）
    void scheduleReconnect(int delayMs);
    /// 真正执行一次重连尝试（由 m_reconnectTimer 触发）
    void attemptReconnect();
    /// 断流后自动重连（换新凭证再推），最多 3 次
    void onStreamError(const QString &msg);
    void on_pb_end_clicked();     // 结束
    void on_pb_setUrl_clicked();  // 设置直播地址

    void on_cb_camera_toggled(bool checked);           // 摄像头开关
    void on_cb_desktop_toggled(bool checked);          // 桌面开关
    void on_cb_audio_toggled(bool checked);            // 声音开关
    void on_cmb_cameraDevice_currentIndexChanged(int index); // 切换摄像头设备
    void on_cmb_audioDevice_currentIndexChanged(int index);  // 切换录音设备

    void slot_recordStarted(QString url);
    void slot_recordError(QString msg);
    void slot_recordFinished(QString url, qint64 frameCount);
    void slot_durationTick();

private:
    bool openCamera(int deviceIndex);
    void closeCamera();
    bool openAudio();               // 打开录音设备
    void closeAudio();              // 释放录音设备
    void initAudioDevices();        // 列出录音设备
    void updateUiState();
    void setStatus(const QString &text);
    void refreshWindowTitle();
    void loadLastUrl();
    void saveLastUrl(const QString &url);
    void stopLive();
    /// 用指定地址启动推流（开播与自动重连共用）
    void startPushWithUrl(const QString &url);

    Ui::LiveWindow *ui;
    PicInPic_Read *m_capture;          // 采集 + 画中画合成(OpenCV)
    SaveVideoFileThread *m_pusher;     // 编码 + RTMP 推流(FFmpeg)
    CameraWindow *m_cameraWindow;      // 独立摄像头窗口
    Audio_Read *m_audio;               // 声音采集(QAudioInput)
    QProgressBar *m_audioBar = nullptr;   // 麦克风电平条
    QLabel       *m_audioStateLabel = nullptr;
    QTimer       *m_audioWatch = nullptr; // 监听"多久没收到电平"，判定无声
    qint64        m_lastLevelMs = 0;

    QTimer m_durationTimer;
    QElapsedTimer m_liveClock;
    QString m_stateText;               // 状态文字(显示在窗口标题上)
    int m_deviceIndex;                 // 当前摄像头序号
    bool m_living;
    QTimer *m_reconnectTimer = nullptr;  ///< 重连重试定时器（单次）
    QString m_currentPushUrl;          ///< 本次推流实际使用的地址（重连复用）
    bool m_pendingReconnect = false;   ///< 已请求新凭证，等回调后重推
    int  m_reconnectAttempts = 0;      ///< 本次直播的自动重连次数（上限 3）
    bool m_hasAudioDevice;             // 是否存在可用的录音设备
};

#endif // LIVEWINDOW_H
