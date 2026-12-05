#include "camerawindow.h"
#include "ui_camerawindow.h"

#include <QCloseEvent>
#include <QGuiApplication>
#include <QScreen>
#include "myopenglwidget.h"

CameraWindow::CameraWindow(QWidget *parent)
    : QWidget(parent)
    , ui(new Ui::CameraWindow)
{
    ui->setupUi(this);

    // 独立顶层窗口, 关闭时只隐藏, 生命周期由主界面统一管理
    setAttribute(Qt::WA_QuitOnClose, false);

    moveToTopLeft();
}

CameraWindow::~CameraWindow()
{
    delete ui;
}

void CameraWindow::closeEvent(QCloseEvent *event)
{
    // 不真关窗口：先通知主界面"用户要关摄像头"，
    // 主界面会取消勾选并调用 closeCamera()，再由它统一隐藏本窗口。
    Q_EMIT SIG_closeRequested();
    event->ignore();
}

// 初始化位置: 屏幕左上角
void CameraWindow::moveToTopLeft()
{
    QPoint topLeft(0, 0);
    if (QScreen *screen = QGuiApplication::primaryScreen())
        topLeft = screen->availableGeometry().topLeft();

    move(topLeft);
}

void CameraWindow::showAtTopLeft()
{
    moveToTopLeft();
    show();
    raise();
}

void CameraWindow::slot_setImage(QImage img)
{
    ui->wdg_camera->slot_setImage(img);
}

void CameraWindow::setCameraInfo(const QString &text)
{
    ui->lb_cameraInfo->setText(text);
}
