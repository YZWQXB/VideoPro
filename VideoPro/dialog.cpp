#include "dialog.h"
#include "ui_dialog.h"
#include "videoplayer.h"
#include<QFileDialog>
#include<QMessageBox>
#include<QDebug>
#include"myopenglwidget.h"
#include<QGuiApplication>
#include<QScreen>
#include<QCloseEvent>
#include<QComboBox>
#include<QStandardPaths>

// 默认路径已删除：统一由 playMedia() 传入，支持本地文件与网络地址

Dialog::Dialog(QWidget *parent)
    : QDialog(parent)
    , ui(new Ui::Dialog)
    , m_firstShow(true)
    , m_pendingSeek(0)
{
    ui->setupUi(this);
    // QDialog 默认只有关闭按钮，这里补上最小化/最大化，跟普通窗口一致
    setWindowFlags(windowFlags() | Qt::WindowMinMaxButtonsHint
                   | Qt::WindowCloseButtonHint | Qt::WindowSystemMenuHint);
    applyDefaultWindowSize();
    m_player=new VideoPlayer;
    connect(m_player,SIGNAL(SIG_getOneImage(QImage)),this,SLOT(slot_setImage(QImage)));
    connect(m_player,SIGNAL(SIG_PlayerStateChanged(int)),this,SLOT(slot_PlayerStateChanged(int)));
    connect(m_player,SIGNAL(SIG_TotalTime(qint64)),this,SLOT(slot_getTotalTime(qint64)));
    connect(ui->slider_progress,SIGNAL(SIG_valueChanged(int)),this,SLOT(slot_videoSliderValueChanged(int)));
    connect(ui->slider_volume,SIGNAL(valueChanged(int)),this,SLOT(slot_volumeChanged(int)));
    connect(&m_timer,SIGNAL(timeout()),this,SLOT(slot_TimerTimeOut()));
    m_timer.setInterval(500);
    slot_PlayerStateChanged(PlayerState::Stop);

    // 双击画面全屏：装到画面控件上，双击事件不会被它吞掉
    ui->wdg_show->installEventFilter(this);

    // 倍速下拉：目前只做样式占位，尺寸收小，不占用进度条空间
    m_speedBox = new QComboBox(this);
    m_speedBox->setObjectName(QStringLiteral("cmb_speed"));
    m_speedBox->setFixedSize(58, 24);
    m_speedBox->addItem(QStringLiteral("1.0x"), 1.0);
    m_speedBox->addItem(QStringLiteral("1.25x"), 1.25);
    m_speedBox->addItem(QStringLiteral("1.5x"), 1.5);
    m_speedBox->addItem(QStringLiteral("2.0x"), 2.0);
    m_speedBox->setToolTip(QStringLiteral("播放倍速"));
    QFont speedFont = m_speedBox->font();
    speedFont.setPixelSize(11);
    m_speedBox->setFont(speedFont);
    ui->horizontalLayout_progress->addWidget(m_speedBox);
    //m_player->setFileName(_DEF_PATH);
}

Dialog::~Dialog()
{
    // 先停播放线程再删 UI：VideoPlayer 是 QThread，
    // 线程还在跑就 delete 会让 Qt 直接 abort（程序异常结束）。
    if (m_player != nullptr)
    {
        m_player->stop(true);
        if (m_player->isRunning())
        {
            // 线程还没退干净（多半卡在网络超时）：不能直接 delete。
            // 断开与窗口的连接，等线程自己结束后 deleteLater 回收。
            QObject::disconnect(m_player, nullptr, this, nullptr);
            QObject::connect(m_player, &QThread::finished,
                             m_player, &QObject::deleteLater);
        }
        else
        {
            delete m_player;
        }
        m_player = nullptr;
    }
    delete ui;
}

//每次打开都按固定的画面尺寸 1460x817(约 16:9) 确定窗口大小
void Dialog::applyDefaultWindowSize()
{
    const QSize videoSize(1460, 817);
    //控制栏高度由布局给出, 保证画面区正好是 1460x817
    const int chromeHeight = ui->wdg_control->sizeHint().height();
    const QSize windowSize(videoSize.width(), videoSize.height() + chromeHeight);

    //不随屏幕分辨率缩放: 任何分辨率下打开都是同一个尺寸
    resize(windowSize);

    QScreen *screen = QGuiApplication::primaryScreen();
    if( screen == nullptr )
        return;

    //居中显示; 桌面比窗口小时贴左上角, 保证标题栏和画面左上角始终可见
    const QRect available = screen->availableGeometry();
    const int x = qMax(available.left(),
                       available.left() + (available.width() - windowSize.width()) / 2);
    const int y = qMax(available.top(),
                       available.top() + (available.height() - windowSize.height()) / 2);
    move(x, y);
}

//首次显示后校正位置, 避免窗口底部/右侧被任务栏或屏幕边缘挡住
void Dialog::showEvent(QShowEvent *event)
{
    QDialog::showEvent(event);

    if( !m_firstShow )
        return;
    m_firstShow = false;

    QScreen *screen = QGuiApplication::primaryScreen();
    if( screen == nullptr )
        return;

    const QRect available = screen->availableGeometry();
    const QRect frame = frameGeometry();

    //窗口比桌面大: 固定贴左上角, 不做任何缩放和位移, 尺寸保持稳定
    if( frame.width() > available.width() || frame.height() > available.height() )
    {
        move(available.topLeft());
        return;
    }

    if( frame.bottom() <= available.bottom() && frame.right() <= available.right() )
        return;

    QPoint pos = frame.topLeft();
    if( frame.bottom() > available.bottom() )
        pos.setY(available.bottom() - frame.height() + 1);
    if( frame.right() > available.right() )
        pos.setX(available.right() - frame.width() + 1);
    //不要让标题栏跑到屏幕外
    pos.setX(qMax(pos.x(), available.left()));
    pos.setY(qMax(pos.y(), available.top()));

    move(pos);
}

bool Dialog::eventFilter(QObject *watched, QEvent *event)
{
    if (watched == ui->wdg_show && event->type() == QEvent::MouseButtonDblClick)
    {
        toggleFullScreen();
        return true;
    }
    return QDialog::eventFilter(watched, event);
}

void Dialog::toggleFullScreen()
{
    if (!m_fullScreen)
    {
        ui->wdg_control->hide();     // 全屏时不显示控制栏，画面占满
        showFullScreen();
        m_fullScreen = true;
    }
    else
    {
        showNormal();
        ui->wdg_control->show();
        m_fullScreen = false;
    }
}

void Dialog::keyPressEvent(QKeyEvent *event)
{
    if (event->key() == Qt::Key_Escape && m_fullScreen)
    {
        toggleFullScreen();
        return;
    }
    QDialog::keyPressEvent(event);
}

void Dialog::closeEvent(QCloseEvent *event)
{
    if (m_player != nullptr)
    {
        emit SIG_closed(int(m_player->getCurrentTime() / 1000000));
        // 关窗就停线程，别让它在后台继续解码（析构前也可能还有几帧要收尾）
        m_player->stop(true);
    }
    QDialog::closeEvent(event);
}

void Dialog::playMedia(const QString &url, const QString &title, int startSec)
{
    if (url.isEmpty())
        return;

    // 换片前必须先停：旧线程还在往 wdg_show 送帧，直接换源会看到上一部的残影
    m_player->stop(true);
    m_player->setFileName(url);
    ui->lb_videoName->setText(title.isEmpty() ? QFileInfo(url).fileName() : title);
    m_pendingSeek = qMax(0, startSec);
    slot_PlayerStateChanged(PlayerState::Playing);
}

void Dialog::on_pb_start_clicked()
{
    //打开文件 弹出对话框 参数:父窗口, 标题, 默认路径, 筛选器
    const QString defaultDir = QStandardPaths::writableLocation(QStandardPaths::MoviesLocation);
    QString path = QFileDialog::getOpenFileName(this,"选择要播放的文件" , defaultDir,
                                                "视频文件 (*.flv *.rmvb *.avi *.MP4 *.mkv);; 所有文件(*.*);;");
    if(!path.isEmpty())
    {
        qDebug()<< path ;
        QFileInfo info(path);
        if( info.exists() )
        {
            m_player->stop( true ); //如果播放 你要先关闭
            m_player->setFileName(path);
            ui->lb_videoName->setText( info.baseName() );
            slot_PlayerStateChanged(PlayerState::Playing);
        }
        else
        {
            QMessageBox::information( this, "提示" , "打开文件失败");
        }
    }
}

void Dialog::slot_setImage(QImage img)
{
    //实现视频加速渲染
    ui->wdg_show->slot_setImage(img);
}


void Dialog::on_pb_resume_clicked()
{
    if( isStop ) return;
    m_player->play();
    if(m_player->playerstate() == PlayerState::Playing)
    {
        ui->pb_resume->hide();
        ui->pb_pause->show();
        this->update();
    }
}


void Dialog::on_pb_pause_clicked()
{
    if( isStop ) return;//停止状态自然不能播放
    m_player->pause();
    if( m_player->playerstate() == PlayerState::Pause)
    {
        ui->pb_pause->hide();
        ui->pb_resume->show();

        this->update();
    }
}


void Dialog::on_pb_stop_clicked()
{
    m_player->stop(true);
}

void Dialog::slot_volumeChanged(int value)
{
    m_player->setVolume(value);
}

void Dialog::slot_PlayerStateChanged(int state)
{
    switch( state )
    {
    case PlayerState::Stop:
        qDebug()<< "VideoPlayer::Stop";
        m_timer.stop();
        ui->slider_progress->setValue(0);
        ui->lb_totalTime->setText("00:00:00");
        ui->lb_curTime->setText("00:00:00");
        ui->lb_videoName->setText("");
        ui->pb_pause->hide();
        ui->pb_resume->show();

        this->update();
        isStop = true;
        break;
    case PlayerState::Playing:
        qDebug()<< "VideoPlayer::Playing";
        ui->pb_resume->hide();
        ui->pb_pause->show();
        m_timer.start();
        this->update();
        isStop = false;
        break;
    }
}

//获取视频全部时间
void Dialog::slot_getTotalTime(qint64 uSec)
{
    qint64 Sec = uSec/1000000;
    ui->slider_progress->setRange(0,Sec);//精确到秒
    QString hStr = QString("00%1").arg(Sec/3600);
    QString mStr = QString("00%1").arg(Sec/60);
    QString sStr = QString("00%1").arg(Sec%60);
    QString str =
            QString("%1:%2:%3").arg(hStr.right(2)).arg(mStr.right(2)).arg(sStr.right(2));
    ui->lb_totalTime->setText(str);

    // 续播只能等时长出来再跳：此时解码链路已建立，seek 才会被真正执行
    if (m_pendingSeek > 0 && Sec > 0)
    {
        const int limit = int(Sec) - 2;
        const int target = qMin(m_pendingSeek, limit > 0 ? limit : 0);
        if (target > 0)
            m_player->seek(qint64(target) * 1000000);
        m_pendingSeek = 0;
    }
}

//获取当前视频时间定时器
void Dialog::slot_TimerTimeOut()
{
    if (QObject::sender() == &m_timer)
    {
        qint64 Sec = m_player->getCurrentTime()/1000000;
        m_syncingProgress = true;
        ui->slider_progress->setValue(Sec);
        m_syncingProgress = false;
        QString hStr = QString("00%1").arg(Sec/3600);
        QString mStr = QString("00%1").arg(Sec/60%60);
        QString sStr = QString("00%1").arg(Sec%60);
        QString str =
                QString("%1:%2:%3").arg(hStr.right(2)).arg(mStr.right(2)).arg(sStr.right(2));
        ui->lb_curTime->setText(str);
        if(ui->slider_progress->value() == ui->slider_progress->maximum()
                && m_player->playerstate() == PlayerState::Stop)
        {
            slot_PlayerStateChanged( PlayerState::Stop );
        }else if(ui->slider_progress->value() + 1 ==
                 ui->slider_progress->maximum()
                && m_player->playerstate() == PlayerState::Stop)
        {
            slot_PlayerStateChanged( PlayerState::Stop );
        }
    }
}

//视频进度通过手动点击/拖动改变
void Dialog::slot_videoSliderValueChanged(int value)
{
    // setValue() 也会发 valueChanged，且 sender() 同样是 slider，
    // 只靠 sender 判断会把"程序刷新进度"误当成"用户跳转"→ 每 500ms 强制 seek 一次。
    if (m_syncingProgress)
        return;     // 只挡"定时器回写进度"这一种，点击/拖动都要跳

    m_player->seek((qint64)value * 1000000);    // value 秒
}


void Dialog::debugSeekTo(int sec)
{
    if (m_player != nullptr)
        m_player->seek(static_cast<int64_t>(sec) * 1000000);
}
