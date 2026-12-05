#ifndef CAMERAWINDOW_H
#define CAMERAWINDOW_H

#include <QWidget>
#include <QImage>

QT_BEGIN_NAMESPACE
namespace Ui { class CameraWindow; }
QT_END_NAMESPACE

/**
 * @brief 独立的摄像头预览窗口
 *
 * 职责边界: 只负责把摄像头画面显示出来(与 PDF 中 wdg_video 同样的显示方式).
 * 不参与推流, 不参与画中画合成. 初始化时位于屏幕左上角.
 */
class CameraWindow : public QWidget
{
    Q_OBJECT

public:
    explicit CameraWindow(QWidget *parent = nullptr);
    ~CameraWindow() override;

signals:
    /// 用户点了窗口的关闭按钮：主界面据此关闭摄像头并取消勾选
    void SIG_closeRequested();

public:
    /// 显示并复位到屏幕左上角（主界面按状态调用，避免小窗跑到别处）
    void showAtTopLeft();

public slots:
    void slot_setImage(QImage img);
    void setCameraInfo(const QString &text);

protected:
    void closeEvent(QCloseEvent *event) override;

private:
    void moveToTopLeft();

    Ui::CameraWindow *ui;
};

#endif // CAMERAWINDOW_H
