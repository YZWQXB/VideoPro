#ifndef DIALOG_H
#define DIALOG_H

#include <QDialog>
#include <QTimer>
#include "videoplayer.h"

class QComboBox;

QT_BEGIN_NAMESPACE
namespace Ui { class Dialog; }
QT_END_NAMESPACE

class Dialog : public QDialog
{
    Q_OBJECT

public:
    Dialog(QWidget *parent = nullptr);
    ~Dialog();

    /// 直接播放一个地址（本地路径或 http/rtmp 均可，交给 avformat 判断）
    void playMedia(const QString &url, const QString &title = QString(), int startSec = 0);
    /// 调试用：跳到指定秒（用于量跳转延迟）
    void debugSeekTo(int sec);

protected:
    void showEvent(QShowEvent *event) override;
    /// 双击画面进入/退出全屏；全屏时按 Esc 退出
    bool eventFilter(QObject *watched, QEvent *event) override;
    void keyPressEvent(QKeyEvent *event) override;

signals:
    /// 窗口关闭时把当前位置（秒）带出去，供"观看历史"续播用
    void SIG_closed(int positionSec);

protected:
    void closeEvent(QCloseEvent *event) override;

private slots:
    void on_pb_start_clicked();
    void slot_setImage(QImage img);

    void slot_PlayerStateChanged(int state);

    void on_pb_resume_clicked();

    void on_pb_pause_clicked();

    void on_pb_stop_clicked();

    void slot_getTotalTime(qint64 uSec);

    void slot_TimerTimeOut();

    void slot_videoSliderValueChanged(int value);

    void slot_volumeChanged(int value);

private:
    void applyDefaultWindowSize();
    /// 全屏 <-> 还原：全屏时隐藏控制栏，退出时恢复
    void toggleFullScreen();
    bool m_fullScreen = false;
    /// 定时器回写进度时置位，避免 setValue() 反过来触发 seek（每 500ms 强跳一次的元凶）
    bool m_syncingProgress = false;
    QComboBox *m_speedBox = nullptr;   ///< 倍速选择（1.0x/1.25x/1.5x/2.0x）

    Ui::Dialog *ui;
    VideoPlayer *m_player;
    QTimer m_timer;
    bool isStop;//代表当前是否是停止状态
    int  m_pendingSeek;   // >0 表示时长一到就跳（续播用，打开前 seek 无效）
    bool m_firstShow;//首次显示时校正窗口位置
};
#endif // DIALOG_H
