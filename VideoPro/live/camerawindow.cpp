#include "camerawindow.h"
#include "ui_camerawindow.h"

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

// 初始化位置: 屏幕左上角
void CameraWindow::moveToTopLeft()
{
    QPoint topLeft(0, 0);
    if (QScreen *screen = QGuiApplication::primaryScreen())
        topLeft = screen->availableGeometry().topLeft();

    move(topLeft);
}

void CameraWindow::slot_setImage(QImage img)
{
    ui->wdg_camera->slot_setImage(img);
}

void CameraWindow::setCameraInfo(const QString &text)
{
    ui->lb_cameraInfo->setText(text);
}
