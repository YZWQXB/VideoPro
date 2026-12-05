#include "livewindow.h"
#include "../net/apicontract.h"
#include "../net/netclient.h"
#include "ui_livewindow.h"
#include <QDateTime>
#include <QProgressBar>

#include <QSettings>
#include <QMessageBox>
#include <QCloseEvent>
#include <QDebug>
#include <QAudioDeviceInfo>
#include <QAudio>

#include "common.h"
#include "picinpic_read.h"
#include "savevideofilethread.h"
#include "audio_read.h"
#include "camerawindow.h"
#include "myopenglwidget.h"

// 设置项与 VideoPro 主界面共用同一个组织/应用名，推流地址在设置页也能看到
static const char *kSettingsOrg = "VideoPro";
static const char *kSettingsApp = "client";
static const char *kKeyPushUrl = "live/pushUrl";

LiveWindow::LiveWindow(QWidget *parent)
    : QWidget(parent)
    , ui(new Ui::LiveWindow)
    , m_capture(new PicInPic_Read(this))
    , m_pusher(new SaveVideoFileThread(this))
    , m_cameraWindow(nullptr)
    , m_audio(new Audio_Read(this))
    , m_deviceIndex(0)
    , m_living(false)
    , m_hasAudioDevice(false)
{
    ui->setupUi(this);
    setWindowFlags(windowFlags() | Qt::WindowMinMaxButtonsHint
                   | Qt::WindowCloseButtonHint | Qt::WindowSystemMenuHint);

    // ---- 摄像头设备下拉: 默认设备 + 设备 1~3, 序号即 OpenCV 的 index ----
    ui->cmb_cameraDevice->addItem(QStringLiteral("设备 1"));
    ui->cmb_cameraDevice->addItem(QStringLiteral("设备 2"));
    ui->cmb_cameraDevice->addItem(QStringLiteral("设备 3"));

    // ---- 录音设备下拉 ----
    initAudioDevices();

    // ---- 独立摄像头窗口: 初始化在屏幕左上角 ----
    m_cameraWindow = new CameraWindow();
    connect(m_cameraWindow, &CameraWindow::SIG_closeRequested,
            this, &LiveWindow::onCameraWindowClosed);
    // 初始不显示：只有勾选摄像头且桌面同时开启时才需要小窗

    // ---- 采集 -> 界面 ----
    connect(m_capture, SIGNAL(SIG_sendVideoFrame(QImage)),
            this, SLOT(slot_videoFrame(QImage)));
    connect(m_capture, SIGNAL(SIG_sendPicInPic(QImage)),
            this, SLOT(slot_cameraFrame(QImage)));

    // ---- 采集数据 -> 编码推流线程 ----
    // 两个对象同处主线程, 此处使用直连: 入队动作很轻(仅一次入队), 真正编码在 run() 中完成
    connect(m_capture, SIGNAL(SIG_sendVideoFrameData(uint8_t*,int)),
            m_pusher, SLOT(slot_writeVideoFrame(uint8_t*,int)),
            Qt::DirectConnection);
    // 麦克风电平条：主播用它确认"推出去的到底有没有声音"
    m_audioBar = new QProgressBar(this);
    m_audioBar->setRange(0, 100);
    m_audioBar->setValue(0);
    m_audioBar->setTextVisible(false);
    m_audioBar->setFixedHeight(12);
    m_audioBar->setToolTip(QStringLiteral("麦克风实时电平：-60dB 到 0dB 映射为 0-100"));
    m_audioBar->setStyleSheet(QStringLiteral(
        "QProgressBar{border:1px solid #D5D8DC;border-radius:6px;background:#EDEFF2;}"
        "QProgressBar::chunk{background:#22C55E;border-radius:5px;}"));
    ui->verticalLayout_audioDev->addWidget(m_audioBar);

    m_audioStateLabel = new QLabel(QStringLiteral("麦克风未开启"), this);
    QFont stateFont = m_audioStateLabel->font();
    stateFont.setPixelSize(11);
    m_audioStateLabel->setFont(stateFont);
    m_audioStateLabel->setStyleSheet(QStringLiteral("color:#9499A0;"));
    ui->verticalLayout_audioDev->addWidget(m_audioStateLabel);

    // 连续 1.2 秒收不到电平回调 → 判定"无声音"（设备被占用/系统静音/线没插）
    m_audioWatch = new QTimer(this);
    m_audioWatch->setInterval(600);
    connect(m_audioWatch, &QTimer::timeout, this, [this]() {
        if (!m_audio->isOpen())
        {
            m_audioBar->setValue(0);
            m_audioStateLabel->setText(QStringLiteral("麦克风未开启"));
            m_audioStateLabel->setStyleSheet(QStringLiteral("color:#9499A0;"));
            return;
        }
        const qint64 silentMs = QDateTime::currentMSecsSinceEpoch() - m_lastLevelMs;
        if (silentMs > 1200)
        {
            m_audioBar->setValue(0);
            m_audioStateLabel->setText(QStringLiteral("无声音：检查设备/系统音量"));
            m_audioStateLabel->setStyleSheet(QStringLiteral("color:#F59E0B;"));
        }
    });
    m_audioWatch->start();

    connect(m_audio, &Audio_Read::SIG_levelChanged, this, [this](int level, bool voiced) {
        m_lastLevelMs = QDateTime::currentMSecsSinceEpoch();
        m_audioBar->setValue(level);
        if (!voiced)
        {
            m_audioBar->setStyleSheet(QStringLiteral(
                "QProgressBar{border:1px solid #D5D8DC;border-radius:6px;background:#EDEFF2;}"
                "QProgressBar::chunk{background:#B9C0C8;border-radius:5px;}"));
            m_audioStateLabel->setText(QStringLiteral("静音（< -60 dB）"));
            m_audioStateLabel->setStyleSheet(QStringLiteral("color:#9499A0;"));
        }
        else
        {
            const QString color = level > 80 ? QStringLiteral("#EF4444") : QStringLiteral("#22C55E");
            m_audioBar->setStyleSheet(QStringLiteral(
                "QProgressBar{border:1px solid #D5D8DC;border-radius:6px;background:#EDEFF2;}"
                "QProgressBar::chunk{background:%1;border-radius:5px;}").arg(color));
            // level 是 -60..0dB 的线性映射，反推 dB 给主播看具体数值
            const int db = qRound(level * 0.6) - 60;
            m_audioStateLabel->setText(level > 80
                    ? QStringLiteral("音量偏大（%1 dB）").arg(db)
                    : QStringLiteral("麦克风正常（%1 dB）").arg(db));
            m_audioStateLabel->setStyleSheet(QStringLiteral("color:#22C55E;"));
        }
    });

    connect(m_audio, SIGNAL(SIG_sendAudioFrameData(uint8_t*,int)),
            m_pusher, SLOT(slot_writeAudioFrameData(uint8_t*,int)),
            Qt::DirectConnection);

    // ---- 推流线程的回调 ----
    connect(m_pusher, SIGNAL(SIG_recordStarted(QString)),
            this, SLOT(slot_recordStarted(QString)));
    connect(&m_durationTimer, &QTimer::timeout, this, [this]() { checkStreamAlive(); });

    // 注意：m_pusher 这个 QThread 对象本身住在 GUI 线程，信号却是工作线程发的，
    // Qt 按"对象所属线程"判定会选 DirectConnection，导致下面两个 lambda
    // 直接在推流线程里执行（里面创建/启动的 QTimer 不会有事件循环，永远不触发）。
    // 所以必须显式指定 QueuedConnection。
    connect(m_pusher, &SaveVideoFileThread::SIG_recordStarted, this,
            [this](const QString &) { m_reconnectAttempts = 0; m_lastErrorAt.invalidate(); },
            Qt::QueuedConnection);
    connect(m_pusher, &SaveVideoFileThread::SIG_recordError, this,
            [this](const QString &msg) { onStreamError(msg); }, Qt::QueuedConnection);

    connect(m_pusher, SIGNAL(SIG_recordError(QString)),
            this, SLOT(slot_recordError(QString)));
    connect(m_pusher, SIGNAL(SIG_recordFinished(QString,qint64)),
            this, SLOT(slot_recordFinished(QString,qint64)));

    // ---- 初始画面源: 桌面 + 摄像头 ----
    m_capture->setDesktopEnabled(ui->cb_desktop->isChecked());
    m_capture->setPictureInPicture(false);
    if (ui->cb_camera->isChecked())
    {
        if (!openCamera(m_deviceIndex))
            ui->cb_camera->setChecked(false);
    }

    // ---- 初始声音源 ----
    if (ui->cb_audio->isChecked() && ui->cb_audio->isEnabled())
    {
        if (!openAudio())
            ui->cb_audio->setChecked(false);
    }

    m_durationTimer.setInterval(1000);
    connect(&m_durationTimer, SIGNAL(timeout()), this, SLOT(slot_durationTick()));

    loadLastUrl();
    setStatus(QStringLiteral("未开播"));
    updateUiState();
}

LiveWindow::~LiveWindow()
{
    stopLive();
    m_audio->UnInit();
    m_capture->slot_closeVideo();

    if (m_cameraWindow != nullptr)
    {
        m_cameraWindow->close();
        delete m_cameraWindow;
        m_cameraWindow = nullptr;
    }

    delete ui;
}

void LiveWindow::closeEvent(QCloseEvent *event)
{
    stopLive();
    m_audio->UnInit();
    m_capture->slot_closeVideo();

    if (m_cameraWindow != nullptr)
    {
        m_cameraWindow->close();
        delete m_cameraWindow;
        m_cameraWindow = nullptr;
    }

    QWidget::closeEvent(event);
}

void LiveWindow::setStreamUrl(const QString &url)
{
    if (url.isEmpty() || !url.toLower().startsWith(QStringLiteral("rtmp")))
        return;
    ui->le_url->setText(url);
    saveLastUrl(url);
}

// ---------------------------------------------------------------------------
// 画面
// ---------------------------------------------------------------------------
void LiveWindow::slot_videoFrame(QImage img)
{
    // 预览区显示的就是推流内容(桌面 / 桌面 + 摄像头小窗)
    ui->wdg_video->slot_setImage(img);
}

void LiveWindow::slot_cameraFrame(QImage img)
{
    if (m_cameraWindow != nullptr)
        m_cameraWindow->slot_setImage(img);
}

// ---------------------------------------------------------------------------
// 摄像头开关与设备切换
// ---------------------------------------------------------------------------
bool LiveWindow::openCamera(int deviceIndex)
{
    if (m_capture->isOpened())
        m_capture->slot_closeVideo();

    if (!m_capture->slot_openVideo(deviceIndex))
    {
        // 打开失败时保留原来的设备序号, 由调用方决定是否回退
        if (m_cameraWindow != nullptr)
            m_cameraWindow->setCameraInfo(QStringLiteral("摄像头打开失败"));
        return false;
    }

    m_deviceIndex = deviceIndex;
    if (m_cameraWindow != nullptr)
    {
        m_cameraWindow->setCameraInfo(QStringLiteral("摄像头 %1  %2fps")
                                      .arg(ui->cmb_cameraDevice->currentText())
                                      .arg(FRAME_RATE));
    }
    return true;
}

void LiveWindow::closeCamera()
{
    m_capture->slot_closeVideo();
    if (m_cameraWindow != nullptr)
    {
        m_cameraWindow->setCameraInfo(QStringLiteral("摄像头已关闭"));
        m_cameraWindow->hide();
    }
}

// ---------------------------------------------------------------------------
// 声音开关与设备切换
// ---------------------------------------------------------------------------
void LiveWindow::initAudioDevices()
{
    const QList<QAudioDeviceInfo> devices =
            QAudioDeviceInfo::availableDevices(QAudio::AudioInput);

    // 填充列表时会触发 currentIndexChanged, 先屏蔽信号
    ui->cmb_audioDevice->blockSignals(true);
    ui->cmb_audioDevice->clear();
    for (int i = 0; i < devices.size(); ++i)
        ui->cmb_audioDevice->addItem(devices.at(i).deviceName());
    ui->cmb_audioDevice->blockSignals(false);

    const bool hasDevice = !devices.isEmpty();
    m_hasAudioDevice = hasDevice;
    ui->cb_audio->setEnabled(hasDevice);

    if (!hasDevice)
    {
        ui->cmb_audioDevice->addItem(QStringLiteral("无可用录音设备"));
        ui->cmb_audioDevice->setEnabled(false);
        ui->cb_audio->setChecked(false);
        ui->cb_audio->setToolTip(QStringLiteral("未检测到录音设备，只能推视频流"));
        return;
    }

    ui->cmb_audioDevice->setEnabled(true);
    m_audio->setDeviceName(ui->cmb_audioDevice->currentText());
}

bool LiveWindow::openAudio()
{
    m_audio->setDeviceName(ui->cmb_audioDevice->currentText());
    m_audio->slot_openAudio();
    return m_audio->isOpen();
}

void LiveWindow::closeAudio()
{
    m_audio->slot_closeAudio();
    if (m_audioBar != nullptr)
        m_audioBar->setValue(0);
    if (m_audioStateLabel != nullptr)
    {
        m_audioStateLabel->setText(QStringLiteral("麦克风未开启"));
        m_audioStateLabel->setStyleSheet(QStringLiteral("color:#9499A0;"));
    }
}

void LiveWindow::on_cb_audio_toggled(bool checked)
{
    if (m_living)
    {
        // 直播中不重建音频轨（编码器已按开播时的配置建好），只切静音：
        // 关掉时继续投递静音帧，保证封装器的音画时间轴不被打断（否则会卡流）。
        if (checked && !m_audio->isOpen())
        {
            if (!openAudio())
            {
                QMessageBox::warning(this, QStringLiteral("提示"),
                                     QStringLiteral("打开录音设备失败：%1")
                                     .arg(m_audio->lastError()));
                QSignalBlocker blocker(ui->cb_audio);
                ui->cb_audio->setChecked(false);
                return;
            }
        }
        m_audio->setMuted(!checked);
        updateUiState();
        return;
    }

    if (checked)
    {
        if (!openAudio())
        {
            QMessageBox::warning(this, QStringLiteral("提示"),
                                 QStringLiteral("打开录音设备失败：%1")
                                 .arg(m_audio->lastError()));
            QSignalBlocker blocker(ui->cb_audio);
            ui->cb_audio->setChecked(false);
        }
        else
        {
            m_audio->setMuted(false);
        }
    }
    else
    {
        closeAudio();
    }

    updateUiState();
}

void LiveWindow::on_cmb_audioDevice_currentIndexChanged(int index)
{
    Q_UNUSED(index)
    if (m_living || !ui->cb_audio->isChecked())
        return;

    // 换设备: 先释放旧设备, 再按新设备重开
    closeAudio();
    if (!openAudio())
    {
        QMessageBox::warning(this, QStringLiteral("提示"),
                             QStringLiteral("该录音设备不可用：%1").arg(m_audio->lastError()));
        ui->cb_audio->setChecked(false);
    }
}

void LiveWindow::on_cb_camera_toggled(bool checked)
{
    if (checked)
    {
        if (!openCamera(m_deviceIndex))
        {
            QMessageBox::warning(this, QStringLiteral("提示"),
                                 QStringLiteral("摄像头打开失败，请检查设备是否被其他程序占用"));
            QSignalBlocker blocker(ui->cb_camera);
            ui->cb_camera->setChecked(false);
        }
    }
    else
    {
        closeCamera();
    }

    syncCameraWindow();
    updateUiState();
}

void LiveWindow::onCameraWindowClosed()
{
    // 用户点小窗的关闭按钮 = 关摄像头：勾选状态要同步，否则下次开播又自动打开
    {
        QSignalBlocker blocker(ui->cb_camera);
        ui->cb_camera->setChecked(false);
    }
    closeCamera();
    syncCameraWindow();
    updateUiState();
}

void LiveWindow::syncCameraWindow()
{
    if (m_cameraWindow == nullptr)
        return;

    const bool cameraOn = ui->cb_camera->isChecked() && m_capture->isOpened();
    const bool desktopOn = ui->cb_desktop->isChecked();

    // 只有"桌面 + 摄像头"才显示左上角小窗：
    // 桌面关掉时摄像头直接当主画面，不需要小窗；两者都关是"离开"状态。
    const bool shouldShow = cameraOn && desktopOn;
    if (shouldShow)
        m_cameraWindow->showAtTopLeft();
    else
        m_cameraWindow->hide();
}

void LiveWindow::on_cb_desktop_toggled(bool checked)
{
    m_capture->setDesktopEnabled(checked);
    syncCameraWindow();
}

void LiveWindow::on_cmb_cameraDevice_currentIndexChanged(int index)
{
    if (m_living)
        return;

    if (!ui->cb_camera->isChecked())
    {
        // 摄像头没勾选时只记录选择, 下次打开摄像头再生效
        m_deviceIndex = index;
        return;
    }

    if (openCamera(index))
        return;

    // 设备不可用: 先把下拉框回退到原设备, 再尝试恢复原设备的采集
    ui->cmb_cameraDevice->blockSignals(true);
    ui->cmb_cameraDevice->setCurrentIndex(m_deviceIndex);
    ui->cmb_cameraDevice->blockSignals(false);

    if (openCamera(m_deviceIndex))
    {
        if (m_cameraWindow != nullptr)
            m_cameraWindow->setCameraInfo(QStringLiteral("该设备不可用, 已回退到 %1")
                                          .arg(ui->cmb_cameraDevice->currentText()));
        return;
    }

    // 原设备也打不开(通常是被其他程序占用), 只能把摄像头关掉
    ui->cb_camera->setChecked(false);
    if (m_cameraWindow != nullptr)
        m_cameraWindow->setCameraInfo(QStringLiteral("摄像头不可用"));
}

// ---------------------------------------------------------------------------
// 开始直播
// ---------------------------------------------------------------------------
void LiveWindow::on_pb_start_clicked()
{
    if (m_living)
        return;

    const QString url = ui->le_url->text().trimmed();
    if (url.isEmpty())
    {
        QMessageBox::information(this, QStringLiteral("提示"),
                                 QStringLiteral("请先填写直播推流地址，例如\n"
                                                "rtmp://127.0.0.1:1935/live/guest_videopro-live-2026"));
        return;
    }
    if (!url.toLower().startsWith(QStringLiteral("rtmp")))
    {
        QMessageBox::warning(this, QStringLiteral("地址无效"),
                             QStringLiteral("直播地址需以 rtmp:// 或 rtmps:// 开头"));
        return;
    }

    const bool useCamera = ui->cb_camera->isChecked();
    const bool useDesktop = ui->cb_desktop->isChecked();
    if (!useCamera && !useDesktop)
    {
        QMessageBox::information(this, QStringLiteral("提示"),
                                 QStringLiteral("请至少勾选一个画面源（摄像头 / 桌面）"));
        return;
    }

    if (useCamera && !m_capture->isOpened() && !openCamera(m_deviceIndex))
    {
        QMessageBox::warning(this, QStringLiteral("提示"),
                             QStringLiteral("摄像头打开失败，无法开始直播"));
        return;
    }

    // 桌面铺底 + 摄像头小窗(两个都勾选时才是画中画)
    m_capture->setDesktopEnabled(useDesktop);
    m_capture->setPictureInPicture(useCamera && useDesktop);

    // 声音: 勾了但设备还没开(比如上次结束后被释放)就先打开, 打不开就退回只推视频
    if (ui->cb_audio->isChecked() && ui->cb_audio->isEnabled() && !m_audio->isOpen())
    {
        if (!openAudio())
        {
            QMessageBox::warning(this, QStringLiteral("提示"),
                                 QStringLiteral("录音设备打开失败，本次只推视频流：%1")
                                 .arg(m_audio->lastError()));
            ui->cb_audio->setChecked(false);
        }
    }

    startPushWithUrl(url);
}

// 开播与"断流自动重连"共用：只负责组装格式并启动推流线程，
// 采集/麦克风的生命周期由调用方管理。
void LiveWindow::startPushWithUrl(const QString &url)
{
    STRU_AV_FORMAT format;
    format.fileName = url;
    const QSize size = m_capture->frameSize();
    format.width = size.width();
    format.height = size.height();
    format.frameRate = FRAME_RATE;
    format.isContainVideo = true;
    // 只要有录音设备就把音频轨建进编码器：
    // 否则直播中打开"声音"无法补轨（编码器配置不能中途改）。
    if (m_hasAudioDevice && !m_audio->isOpen())
        openAudio();
    m_audio->setMuted(!(ui->cb_audio->isChecked() && m_audio->isOpen()));
    format.isContainAudio = m_hasAudioDevice && m_audio->isOpen();

    qInfo("[live] startPushWithUrl %s", qPrintable(url));
    m_living = true;
    m_liveClock.start();
    m_durationTimer.start();
    setStatus(QStringLiteral("连接中 ..."));
    updateUiState();

    m_pusher->slot_setInfo(format);
}

// 推流写失败：换一张凭证后自动重推（一次性凭证用掉即失效，不能拿旧地址重连）
void LiveWindow::checkStreamAlive()
{
    if (!m_living)
        return;
    // 8 秒没有任何成功写入就认为链路已断（静默断网时写调用可能一直不返回）
    if (m_pusher->isRunning() && m_pusher->msSinceLastWrite() > 8000)
        onStreamError(QStringLiteral("链路超时无数据"));
}

void LiveWindow::onStreamError(const QString &msg)
{
    if (!m_living)
        return;

    // 防抖：一次断流会连着报好几个错误
    if (m_lastErrorAt.isValid() && m_lastErrorAt.elapsed() < 1500)
        return;
    m_lastErrorAt.restart();

    qWarning("[live] 推流中断：%s，停止直播", qPrintable(msg));

    // 停止推流并回到"未开播"状态：
    // 与其自动重连（重连链在当前线程模型下不可靠），不如让用户看到明确状态再手动重开。
    m_pusher->slot_closeRecord();
    m_capture->setPictureInPicture(false);
    closeAudio();

    m_living = false;
    m_durationTimer.stop();
    updateUiState();
    setStatus(QStringLiteral("推流已中断：%1").arg(msg));
}


// ---------------------------------------------------------------------------
// 结束直播
// ---------------------------------------------------------------------------
void LiveWindow::on_pb_end_clicked()
{
    stopLive();
    setStatus(QStringLiteral("已结束"));
}

void LiveWindow::on_pb_setUrl_clicked()
{
    const QString url = ui->le_url->text().trimmed();
    if (url.isEmpty() || !url.toLower().startsWith(QStringLiteral("rtmp")))
    {
        QMessageBox::warning(this, QStringLiteral("地址无效"),
                             QStringLiteral("直播地址需以 rtmp:// 或 rtmps:// 开头"));
        return;
    }

    saveLastUrl(url);
    QMessageBox::information(this, QStringLiteral("设置成功"),
                             QStringLiteral("直播地址已保存:\n%1").arg(url));
}

// ---------------------------------------------------------------------------
// 推流线程回调
// ---------------------------------------------------------------------------
void LiveWindow::slot_recordStarted(QString url)
{
    Q_UNUSED(url)
    setStatus(QStringLiteral("直播中"));
}

void LiveWindow::slot_recordError(QString msg)
{
    qWarning() << "live error:" << msg;
    m_living = false;
    m_durationTimer.stop();
    m_capture->setPictureInPicture(false);
    setStatus(QStringLiteral("连接失败"));
    updateUiState();
    QMessageBox::warning(this, QStringLiteral("直播错误"), msg);
}

void LiveWindow::slot_recordFinished(QString url, qint64 frameCount)
{
    Q_UNUSED(url)
    Q_UNUSED(frameCount)


    m_living = false;
    m_durationTimer.stop();
    updateUiState();
    setStatus(QStringLiteral("已结束"));
}

void LiveWindow::slot_durationTick()
{
    refreshWindowTitle();
}

// ---------------------------------------------------------------------------
// 状态
// ---------------------------------------------------------------------------
void LiveWindow::updateUiState()
{
    ui->pb_start->setEnabled(!m_living);
    ui->pb_end->setEnabled(m_living);

    // 地址与设备选择在直播中锁住（换设备要重建采集/编码，风险高）；
    // 但"摄像头 / 桌面 / 声音"三个开关必须允许实时切换。
    ui->le_url->setEnabled(!m_living);
    ui->pb_setUrl->setEnabled(!m_living);
    ui->cmb_cameraDevice->setEnabled(!m_living);
    ui->cmb_audioDevice->setEnabled(!m_living && m_hasAudioDevice);
    ui->cb_camera->setEnabled(true);
    ui->cb_desktop->setEnabled(true);
    ui->cb_audio->setEnabled(m_hasAudioDevice);

    refreshWindowTitle();
}

void LiveWindow::setStatus(const QString &text)
{
    m_stateText = text;
    refreshWindowTitle();
    emit SIG_liveStateChanged(m_living, m_stateText);
}

// 界面里没有单独的状态栏, 状态和开播时长直接显示在窗口标题上
void LiveWindow::refreshWindowTitle()
{
    QString title = QStringLiteral("VideoPro - 直播工作室 · %1").arg(m_stateText);

    if (m_living && m_liveClock.isValid())
    {
        const qint64 secs = m_liveClock.elapsed() / 1000;
        title += QStringLiteral("  %1:%2:%3")
                .arg(secs / 3600, 2, 10, QLatin1Char('0'))
                .arg((secs / 60) % 60, 2, 10, QLatin1Char('0'))
                .arg(secs % 60, 2, 10, QLatin1Char('0'));
    }

    setWindowTitle(title);
}

void LiveWindow::stopLive()
{
    if (!m_living)
        return;

    m_durationTimer.stop();
    // 结束推流(冲刷音视频编码器并断开连接), 退出画中画, 预览回到桌面
    m_pusher->slot_closeRecord();
    m_capture->setPictureInPicture(false);
    // 释放麦克风, 下次开播时按勾选状态重新打开
    closeAudio();

    m_living = false;
    updateUiState();
}

void LiveWindow::loadLastUrl()
{
    QSettings settings(QString::fromLatin1(kSettingsOrg), QString::fromLatin1(kSettingsApp));
    QString url = settings.value(QString::fromLatin1(kKeyPushUrl)).toString().trimmed();

    // 没有保存过就按"设置里的服务器 IP + 密钥"生成，别再写死 127.0.0.1 让用户手工粘
    if (url.isEmpty())
    {
        const QString host = settings.value(QStringLiteral("server/host"),
                                            QStringLiteral("127.0.0.1")).toString().trimmed();
        url = QStringLiteral("rtmp://%1:1935/live/u0_videopro-live-2026").arg(host);
    }
    ui->le_url->setText(url);
}

void LiveWindow::saveLastUrl(const QString &url)
{
    QSettings settings(QString::fromLatin1(kSettingsOrg), QString::fromLatin1(kSettingsApp));
    settings.setValue(QString::fromLatin1(kKeyPushUrl), url);
}
