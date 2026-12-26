#include "videomenu.h"
#include "ui_videomenu.h"
#include "dialog.h"
#include "live/livewindow.h"
#include "loadlogin.h"
#include "net/livepushclient.h"
#include "net/netclient.h"
#include "net/thumbnailloader.h"
#include "locallibrary.h"
#include "net/uploadmanager.h"
#include "scanthread.h"
#include "ui/theme.h"
#include "ui/previewplayer.h"
#include "ui/videocarddelegate.h"

#include <QFrame>
#include <QAbstractItemView>
#include <QGridLayout>
#include <QHeaderView>
#include <QTableWidget>
#include <QVBoxLayout>
#include <QLabel>
#include <QSpacerItem>
#include <QLineEdit>
#include <QMessageBox>
#include <QMouseEvent>
#include <QScrollArea>
#include <QDateTime>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QFileDialog>
#include <QListWidget>
#include <QMenu>
#include <QMimeData>
#include <QComboBox>
#include <QDesktopServices>
#include <QFileInfo>
#include <QUrl>
#include <QTcpSocket>
#include <QRegularExpression>
#include <QFormLayout>
#include <QPlainTextEdit>
#include <QUrl>
#include <QHBoxLayout>
#include <QPixmap>
#include <QPushButton>
#include <QScrollBar>
#include <QSettings>
#include <QStandardItemModel>
#include <QStyle>
#include <QTimer>

/**
 * 主界面实现（仅视图层）
 * ---------------------------------------------------------------------------
 * 页面索引与 .ui 里 QStackedWidget 的顺序严格对应：
 *   0 page_home     首页推荐（推荐位 6 条 + 分类筛选）
 *   1 page_live     直播广场
 *   2 page_tv       电视频道
 *   3 page_fav      我的收藏
 *   4 page_history  观看历史
 *   5 page_library  本地媒体库
 *   6 page_upload   上传管理
 *   7 page_settings 设置（推流地址 / 业务服务器 / 缓存目录）
 * 短视频页已移除：刷视频入口统一到首页推荐。
 * 侧栏与顶栏是两组独立的互斥按钮，切页面时要手动同步选中态。
 */
namespace {
/// 清掉本机保存的推流地址/过期时间：里面是一次性凭证，登出后不应继续留在本机
void forgetIssuedPushUrl()
{
    QSettings settings(QStringLiteral("VideoPro"), QStringLiteral("client"));
    settings.remove(QStringLiteral("live/pushUrl"));
    settings.remove(QStringLiteral("live/pushExpireAt"));
    settings.sync();
}
} // namespace

VideoMenu::VideoMenu(QWidget *parent) :
    QDialog(parent),
    ui(new Ui::VideoMenu),
    m_liveWindow(nullptr),
    m_homeModel(nullptr),
    m_favModel(nullptr),
    m_liveModel(nullptr),
    m_homeDelegate(nullptr),
    m_favDelegate(nullptr),
    m_liveDelegate(nullptr),
    m_thumbs(nullptr),
    m_homeHint(nullptr),
    m_favHint(nullptr),
    m_liveHint(nullptr),
    m_uploads(nullptr),
    m_library(nullptr),
    m_scanner(nullptr),
    m_scanAdded(0),
    m_homePage(0),
    m_homeTotal(0),
    m_expectingTv(false),
    m_uploadCategory(nullptr),
    m_failButton(nullptr),
    m_failDialog(nullptr),
    m_failList(nullptr),
    m_expectingFailures(false),
    m_hoverRow(-1)
{
    ui->setupUi(this);
    // 主界面同样补齐最小化/最大化按钮（QDialog 默认没有）
    setWindowFlags(windowFlags() | Qt::WindowMinMaxButtonsHint
                   | Qt::WindowCloseButtonHint | Qt::WindowSystemMenuHint);
    setAcceptDrops(true);
    setupGrid();
    setupCardViews();
    connectNav();
    setupUploadCategory();
    loadSettings();
    refreshStyle();
    refreshAccountState();
    applyNav(0, QStringLiteral("首页"));

    // ---- 首页分类与推荐 ----
    const QList<QPushButton *> catButtons = {
        ui->pb_catRec, ui->pb_catAnime, ui->pb_catKnowledge,
        ui->pb_catMusic, ui->pb_catGame, ui->pb_catTech, ui->pb_catEntertainment
    };
    for (QPushButton *button : catButtons)
    {
        if (button != nullptr)
            connect(button, &QPushButton::clicked, this, &VideoMenu::onCategoryClicked);
    }
    connect(ui->pb_refreshRecommend, &QPushButton::clicked, this, &VideoMenu::onRefreshRecommend);
    connect(NetClient::instance(), &NetClient::recommendReceived, this, &VideoMenu::onRecommendReceived);

    // 编辑/删除成功后重新拉一遍当前视图，避免界面和库里不一致
    connect(NetClient::instance(), &NetClient::videoUpdated, this, [this](const vp::VideoList &) {
        if (m_category.isEmpty())
            loadRecommend();
        else
            loadCategory(m_category);
    });
    connect(NetClient::instance(), &NetClient::viewReported, this, [this](qint64 vid, int views) {
        // 首页与收藏是两份模型，都要按 vid 找到对应行改数字
        for (QStandardItemModel *model : {m_homeModel, m_favModel})
        {
            if (model == nullptr)
                continue;
            for (int row = 0; row < model->rowCount(); ++row)
            {
                QStandardItem *it = model->item(row);
                if (it != nullptr && it->data(VideoCardDelegate::RoleVid).toLongLong() == vid)
                    it->setData(views, VideoCardDelegate::RoleViews);
            }
        }
    });

    connect(NetClient::instance(), &NetClient::videoRetried, this, [this](qint64) {
        if (m_failDialog != nullptr && m_failDialog->isVisible())
        {
            m_expectingFailures = true;
            NetClient::instance()->fetchFailedTasks();
        }
    });
    connect(NetClient::instance(), &NetClient::videoDeleted, this, [this](qint64) {
        if (m_category.isEmpty())
            loadRecommend();
        else
            loadCategory(m_category);
    });
    connect(NetClient::instance(), &NetClient::videoOpFailed, this, [this](int code, const QString &message) {
        // 1006 在删除/编辑场景下通常是"不是自己的视频"或"已被删掉"，直接说人话
        const QString text = (code == vp::ERR_NOT_FOUND)
                ? QStringLiteral("操作失败：这条视频不存在，或不是你上传的（只能操作自己上传的视频）。")
                : message;
        QMessageBox::warning(this, QStringLiteral("操作失败"), text);
    });

    // ---- 卡片悬停预览：每张卡片一个独立播放器 ----
    ui->lv_home->setMouseTracking(true);
    ui->lv_home->viewport()->installEventFilter(this);
    connect(ui->lv_home, &QListView::entered, this, [this](const QModelIndex &index) {
        startHoverPreview(index);
    });

    // 收藏页同样支持悬停预览（卡片/缩略图本来就和首页共用 VideoCardDelegate）
    ui->lv_fav->setMouseTracking(true);
    ui->lv_fav->viewport()->installEventFilter(this);
    connect(ui->lv_fav, &QListView::entered, this, [this](const QModelIndex &index) {
        startHoverPreview(index);
    });

    // ---- 本地媒体库 ----
    qRegisterMetaType<LocalVideo>("LocalVideo");   // 扫描线程跨线程发信号必须注册
    m_library = new LocalLibrary(this);
    QString libraryError;
    if (m_library->open(&libraryError))
    {
        refreshLibraryTable();
    }
    else
    {
        qWarning("[library] open failed: %s", qPrintable(libraryError));
    }

    connect(ui->pb_addLocal, &QPushButton::clicked, this, [this]() {
        const QStringList files = QFileDialog::getOpenFileNames(
                    this, QStringLiteral("添加本地视频"), QString(),
                    QStringLiteral("视频文件 (*.mp4 *.mkv *.avi *.flv *.mov *.rmvb *.wmv *.ts)"));
        if (!files.isEmpty())
            addLocalFiles(files);
    });
    connect(ui->pb_scanDir, &QPushButton::clicked, this, [this]() {
        const QString dir = QFileDialog::getExistingDirectory(this, QStringLiteral("选择要扫描的目录"));
        if (!dir.isEmpty())
            scanLibraryDirectory(dir);
    });
    ui->tw_library->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(ui->tw_library, &QWidget::customContextMenuRequested, this, &VideoMenu::onLibraryContextMenu);

    connect(ui->tw_library, &QTableWidget::doubleClicked, this, [this](const QModelIndex &index) {
        QTableWidgetItem *item = ui->tw_library->item(index.row(), 0);
        if (item == nullptr)
            return;
        const QString path = item->data(Qt::UserRole).toString();
        if (path.isEmpty())
            return;

        auto *dialog = new Dialog(this);
        dialog->setAttribute(Qt::WA_DeleteOnClose);
        dialog->playMedia(path, item->text(), m_library->progressOf(path));
        connect(dialog, &Dialog::SIG_closed, this, [this, path](int seconds) {
            m_library->upsertProgress(path, seconds);
            refreshLibraryTable();
        });
        dialog->show();
    });

    // 等一帧再请求：此时窗口完成首次布局，delegate 的列宽才算得准
    QTimer::singleShot(0, this, [this]() { loadHomeFeed(); });

    // 布局稳定后再排一次：QListView 在窗口未显示、高度未定时算出的换行位置不可靠
    QTimer::singleShot(300, this, [this]() {
        relayoutCards(ui->lv_home, m_homeDelegate, 2, 4);
    });
}

void VideoMenu::setupGrid()
{
    // 首页/短视频/直播/收藏都改成 QListView + delegate，不再有静态卡片需要按宽度调封面

    // 表格默认按内容给列宽，几列加起来才两百多像素，右边留一大片白。
    // 统一设成按比例铺满，并隐藏行号列、去掉单元格虚线，表头文字左对齐。
    const QVector<QPair<QTableWidget *, QString>> tables = {
        {ui->tw_history, QStringLiteral("还没有观看记录，去首页逛逛吧")},
        {ui->tw_library, QStringLiteral("媒体库还是空的，点右上角「添加本地视频」")},
        {ui->tw_upload,  QStringLiteral("上传队列为空，把文件拖到上面的虚线区即可")}
    };

    for (const QPair<QTableWidget *, QString> &item : tables)
    {
        QTableWidget *table = item.first;
        if (table == nullptr)
            continue;
        QHeaderView *header = table->horizontalHeader();
        header->setSectionResizeMode(QHeaderView::Stretch);
        header->setHighlightSections(false);
        header->setDefaultAlignment(Qt::AlignLeft | Qt::AlignVCenter);
        table->verticalHeader()->setVisible(false);
        table->verticalHeader()->setDefaultSectionSize(40);
        table->setShowGrid(false);
        table->setSelectionBehavior(QAbstractItemView::SelectRows);
        table->setEditTriggers(QAbstractItemView::NoEditTriggers);

        // 空表时给一句提示，否则整块白板看着像没画完。
        // 提示挂在 viewport 的布局里，表格尺寸变化时会自动居中。
        QLabel *hint = new QLabel(item.second, table->viewport());
        hint->setObjectName(QStringLiteral("lb_tableHint"));
        hint->setAlignment(Qt::AlignCenter);
        hint->setAttribute(Qt::WA_TransparentForMouseEvents);
        if (table->viewport()->layout() == nullptr)
            new QVBoxLayout(table->viewport());
        table->viewport()->layout()->addWidget(hint);
        // 有数据时自动隐藏提示
        connect(table->model(), &QAbstractItemModel::rowsInserted, hint, [table, hint]() {
            hint->setVisible(table->model()->rowCount() == 0);
        });
        connect(table->model(), &QAbstractItemModel::rowsRemoved, hint, [table, hint]() {
            hint->setVisible(table->model()->rowCount() == 0);
        });
    }
}

void VideoMenu::fitCover(QLabel *cover)
{
    if (cover == nullptr || cover->width() <= 0)
        return;
    // 16:9 固定比例；同时锁 min/max，避免竖向被拉长变形。
    // 接真实封面图后换成 setPixmap + scaled 即可，比例仍保持一致。
    const int h = qMax(120, cover->width() * 9 / 16);
    if (cover->minimumHeight() == h && cover->maximumHeight() == h)
        return;
    cover->setMinimumHeight(h);
    cover->setMaximumHeight(h);
}

bool VideoMenu::eventFilter(QObject *watched, QEvent *event)
{
    // 鼠标移出列表：停掉所有预览，卡片自动退回缩略图
    if ((watched == ui->lv_home->viewport() || watched == ui->lv_fav->viewport())
            && event->type() == QEvent::Leave)
    {
        stopHoverPreview();
        return QDialog::eventFilter(watched, event);
    }

    // 头像：左键松开时弹账号菜单。按下不处理，避免菜单弹出后"松开"事件落到菜单上
    if (watched == ui->lb_avatar && event->type() == QEvent::MouseButtonRelease)
    {
        auto *mouse = static_cast<QMouseEvent *>(event);
        if (mouse->button() == Qt::LeftButton)
        {
            showAvatarMenu();
            return true;
        }
    }

    if (event->type() == QEvent::Resize)
    {
        QLabel *cover = qobject_cast<QLabel *>(watched);
        if (cover != nullptr && m_covers.contains(cover))
            fitCover(cover);

        // 列表宽度变了要重算列数与卡片高度，否则卡片会挤在一起或留大片空白
        if (watched == ui->lv_home)
            relayoutCards(ui->lv_home, m_homeDelegate, 2, 4);
        else if (watched == ui->lv_fav)
            relayoutCards(ui->lv_fav, m_favDelegate, 2, 4, false);
    }
    return QDialog::eventFilter(watched, event);
}

VideoMenu::~VideoMenu()
{
    clearPreviews();
    delete ui;
}

void VideoMenu::connectNav()
{
    // ---- 顶部导航 ----
    connect(ui->pb_navHome, &QPushButton::clicked, this, &VideoMenu::onNavHome);
    connect(ui->pb_navLive, &QPushButton::clicked, this, &VideoMenu::onNavLive);
    connect(ui->pb_navTV, &QPushButton::clicked, this, &VideoMenu::onNavTV);

    // ---- 侧边栏 ----
    connect(ui->pb_sideHome, &QPushButton::clicked, this, &VideoMenu::onNavHome);
    connect(ui->pb_sideHot, &QPushButton::clicked, this, &VideoMenu::onNavHome);
    connect(ui->pb_sideLive, &QPushButton::clicked, this, &VideoMenu::onNavLive);
    connect(ui->pb_sideTV, &QPushButton::clicked, this, &VideoMenu::onNavTV);
    connect(ui->pb_sideFav, &QPushButton::clicked, this, &VideoMenu::onNavFav);
    connect(ui->pb_sideHistory, &QPushButton::clicked, this, &VideoMenu::onNavHistory);
    connect(ui->pb_sideLibrary, &QPushButton::clicked, this, &VideoMenu::onNavLibrary);
    connect(ui->pb_sideUpload, &QPushButton::clicked, this, &VideoMenu::onNavUpload);
    connect(ui->pb_sideSettings, &QPushButton::clicked, this, &VideoMenu::onNavSettings);

    // ---- 直播工作室：原 recordvideo 的全部功能已并入本工程 ----
    connect(ui->pb_goLive, &QPushButton::clicked, this, &VideoMenu::onStartLiveStudio);
    connect(ui->pb_sideLiveStudio, &QPushButton::clicked, this, &VideoMenu::onStartLiveStudio);

    // ---- 设置页 ----
    connect(ui->pb_saveSettings, &QPushButton::clicked, this, &VideoMenu::saveSettings);
    connect(ui->pb_testConn, &QPushButton::clicked, this, [this]() {
        // 真连一次业务端口，别只做样子
        const QString host = ui->le_serverIp->text().trimmed();
        const int port = ui->sb_serverPort->value();
        ui->lb_netStatus->setText(QStringLiteral("连接中…"));

        auto *probe = new QTcpSocket(this);
        connect(probe, &QTcpSocket::connected, this, [this, probe, host, port]() {
            ui->lb_netStatus->setText(QStringLiteral("连接成功：%1:%2").arg(host).arg(port));
            probe->abort();
            probe->deleteLater();
        });
        // Qt 5.12 没有 errorOccurred，只能用重载版本
        connect(probe, QOverload<QAbstractSocket::SocketError>::of(&QAbstractSocket::error),
                this, [this, probe](QAbstractSocket::SocketError) {
            ui->lb_netStatus->setText(QStringLiteral("连接失败：%1").arg(probe->errorString()));
            probe->deleteLater();
        });
        probe->connectToHost(host, static_cast<quint16>(port));
        QTimer::singleShot(3000, probe, [this, probe]() {
            if (probe->state() != QAbstractSocket::ConnectedState)
            {
                ui->lb_netStatus->setText(QStringLiteral("连接超时"));
                probe->abort();
                probe->deleteLater();
            }
        });
    });
    connect(ui->pb_resetSettings, &QPushButton::clicked, this, [this]() {
        if (QMessageBox::question(this, QStringLiteral("恢复默认"),
                                  QStringLiteral("将清空本地保存的服务器地址、推流地址等设置，确定吗？"))
                != QMessageBox::Yes)
            return;
        QSettings settings(QStringLiteral("VideoPro"), QStringLiteral("client"));
        settings.clear();
        loadSettings();
        syncLiveUrlWithAccount();
        ui->lb_netStatus->setText(QStringLiteral("已恢复默认设置"));
    });

    // ---- 上传队列 ----
    m_uploads = new UploadManager(this);
    connect(ui->pb_startUpload, &QPushButton::clicked, this, [this]() {
        // 队列里没有等待/正在传的任务时，这次点击先让用户选文件。
        // 原来只在 count()==0 时才弹选择框：传完一轮后（旧任务还留在表里）
        // 再点“开始上传”弹不出选择框，删掉视频后想重传同一文件也就无从入口。
        if (!m_uploads->hasPending() && !m_uploads->isBusy())
        {
            const QStringList files = QFileDialog::getOpenFileNames(
                        this, QStringLiteral("选择要上传的视频"), QString(),
                        QStringLiteral("视频文件 (*.mp4 *.flv *.mkv *.mov *.avi)"));
            if (files.isEmpty())
                return;
            addUploadFiles(files);
        }
        m_uploads->start();
        syncUploadButtons();
    });
    connect(ui->pb_cancelUpload, &QPushButton::clicked, this, [this]() {
        m_uploads->cancelAll();
        for (int row = 0; row < ui->tw_upload->rowCount(); ++row)
            refreshUploadRow(row);
        syncUploadButtons();
    });
    connect(m_uploads, &UploadManager::taskAdded, this,
            [this](int index, const QString &name, qint64 size) {
                const int row = ui->tw_upload->rowCount();
                ui->tw_upload->insertRow(row);

                auto *nameItem = new QTableWidgetItem(name);
                nameItem->setData(Qt::UserRole, index);
                ui->tw_upload->setItem(row, 0, nameItem);
                ui->tw_upload->setItem(row, 1, new QTableWidgetItem(
                        QStringLiteral("%1 MB").arg(double(size) / 1024.0 / 1024.0, 0, 'f', 2)));
                ui->tw_upload->setItem(row, 2, new QTableWidgetItem(QStringLiteral("等待中")));
                syncUploadButtons();
            });
    connect(m_uploads, &UploadManager::taskUpdated, this,
            [this](int index, const QString &state, int percent) {
                for (int row = 0; row < ui->tw_upload->rowCount(); ++row)
                {
                    QTableWidgetItem *item = ui->tw_upload->item(row, 0);
                    if (item == nullptr || item->data(Qt::UserRole).toInt() != index)
                        continue;
                    if (auto *cell = ui->tw_upload->item(row, 2))
                    {
                        // 只有"上传中"才显示百分比，完成后不必再挂着 100%
                        cell->setText(state == QStringLiteral("上传中")
                                      ? QStringLiteral("上传中 %1%").arg(percent)
                                      : state);
                    }
                    break;
                }
                syncUploadButtons();
            });
    connect(m_uploads, &UploadManager::overallProgress, this,
            [this](int percent, const QString &speed) {
                ui->pg_overall->setValue(percent);
                ui->lb_uploadSpeed->setText(speed);
            });
    connect(m_uploads, &UploadManager::taskDone, this, [this](int, qint64) {
        // 转码是异步的，等几秒再刷一次首页，让新视频出现在列表里
        QTimer::singleShot(6000, this, [this]() { loadHomeFeed(m_keyword); });
        syncUploadButtons();
    });
    connect(m_uploads, &UploadManager::taskFailed, this,
            [this](int, const QString &message) {
                QMessageBox::warning(this, QStringLiteral("上传失败"), message);
                syncUploadButtons();
            });
    connect(ui->pb_relogin, &QPushButton::clicked, this, &VideoMenu::onRelogin);

    // ---- 右上角头像：点击弹出账号菜单（退出登录） ----
    ui->lb_avatar->setToolTip(QStringLiteral("账号"));
    ui->lb_avatar->installEventFilter(this);
    m_avatarMenu = new QMenu(this);
    m_avatarMenu->setObjectName(QStringLiteral("avatarMenu"));
    // 字号必须设在控件字体上：只写在 QSS 里的话，QMenu 算宽度用的是旧字体，长昵称会被裁
    QFont menuFont = m_avatarMenu->font();
    menuFont.setPixelSize(13);
    m_avatarMenu->setFont(menuFont);
    // 圆角依赖透明窗口背景，否则四角会留白块
    m_avatarMenu->setWindowFlags(m_avatarMenu->windowFlags()
                                 | Qt::FramelessWindowHint | Qt::NoDropShadowWindowHint);
    m_avatarMenu->setAttribute(Qt::WA_TranslucentBackground, true);
    m_avatarTitle = m_avatarMenu->addAction(QStringLiteral("未登录"));
    m_avatarTitle->setEnabled(false);
    m_avatarMenu->addSeparator();
    m_logoutAction = m_avatarMenu->addAction(QStringLiteral("退出登录"));
    m_logoutAction->setObjectName(QStringLiteral("act_logout"));
    connect(m_logoutAction, &QAction::triggered, this, &VideoMenu::logout);

    // 连接状态直接反映到状态栏，断线时用户能立刻看到而不是"点了没反应"
    connect(NetClient::instance(), &NetClient::netStateChanged, this,
            [this](bool online, const QString &detail) {
                ui->lb_netStatus->setText(online ? QStringLiteral("网络：在线")
                                                 : QStringLiteral("网络：%1").arg(detail));
            });
}

void VideoMenu::refreshStyle()
{
    // QStackedWidget 里的子控件在 setupUi 阶段就被 polish 过一次，而 uic 是在
    // retranslateUi（setupUi 末尾）里才 setProperty("role", ...)。样式表按 polish
    // 时刻的属性值算过一次就缓存了，属性后置会导致 [role="..."] 选择器全部失配。
    // 这里对所有子控件强制重算一次样式，属性选择器才会真正生效。
    const QList<QWidget *> widgets = findChildren<QWidget *>();
    for (QWidget *w : widgets)
    {
        w->style()->unpolish(w);
        w->style()->polish(w);
    }
}

void VideoMenu::showPage(int page)
{
    // 页面顺序以 .ui 的 QStackedWidget 为准。这里用控件指针而不是硬编码索引，
    // 以后删页/插页只需要改这张表，不用满项目找 showPage(n)。
    const QList<QPair<QWidget *, QString>> pages = {
        { ui->page_home,     QStringLiteral("首页") },
        { ui->page_live,     QStringLiteral("直播广场") },
        { ui->page_tv,       QStringLiteral("电视频道") },
        { ui->page_fav,      QStringLiteral("我的收藏") },
        { ui->page_history,  QStringLiteral("观看历史") },
        { ui->page_library,  QStringLiteral("本地媒体库") },
        { ui->page_upload,   QStringLiteral("上传管理") },
        { ui->page_settings, QStringLiteral("设置") }
    };
    if (page < 0 || page >= pages.size())
        return;
    applyNav(page, pages.at(page).second);
}

void VideoMenu::applyNav(int page, const QString &title)
{
    const QList<QWidget *> pages = {
        ui->page_home, ui->page_live, ui->page_tv, ui->page_fav,
        ui->page_history, ui->page_library, ui->page_upload, ui->page_settings
    };
    QWidget *target = pages.value(page, nullptr);
    if (target == nullptr)
        return;

    ui->st_content->setCurrentWidget(target);
    if (m_liveTimer != nullptr && target != ui->page_live)
        m_liveTimer->stop();          // 不在直播页就别轮询，省流量
    setWindowTitle(QStringLiteral("VideoPro - %1").arg(title));

    // 隐藏页的 viewport 宽度是 98 这种无效值，切过来后必须重排一次
    if (page == 0)
        QTimer::singleShot(0, this, [this]() { relayoutCards(ui->lv_home, m_homeDelegate, 2, 4); });
    else if (page == 1)
    {
        NetClient::instance()->fetchLiveList();
        QTimer::singleShot(0, this, [this]() { relayoutCards(ui->lv_live, m_liveDelegate, 2, 4); });
    }
    else if (page == 2)
        loadTvChannels();
    else if (page == 3)
    {
        // 没登录就拉收藏必然失败，直接把状态说清楚，别给用户一个空白页
        if (NetClient::instance()->user().token.isEmpty())
            showListHint(ui->lv_fav, QStringLiteral("登录后可查看收藏"), true);
        else
            NetClient::instance()->fetchFavList(1, 50);
    }
    else if (page == 4)
    {
        if (!NetClient::instance()->user().token.isEmpty())
            NetClient::instance()->fetchHistoryList(1, 50);
    }
    else if (page == 1)
    {
        // 直播广场：进页面立刻拉一次，之后每 5 秒刷新，及时反映开播/下播
        if (m_liveTimer == nullptr)
        {
            m_liveTimer = new QTimer(this);
            m_liveTimer->setInterval(60000);   // 只是兜底：正常情况下靠 WebSocket 推送
            connect(m_liveTimer, &QTimer::timeout, this, [this]() {
                if (ui->st_content->currentWidget() == ui->page_live)
                    NetClient::instance()->fetchLiveList();
            });
        }
        NetClient::instance()->fetchLiveList();
        m_liveTimer->start();
    }
    else if (page == 7)
    {
        // 进设置页就把"属于自己的推流地址"算好（按当前登录账号，未登录则 u0）
        syncLiveUrlWithAccount(true);
    }

    // 侧栏与顶栏各自互斥，跨组需要手动对齐
    QPushButton *nav = nullptr;
    QPushButton *side = nullptr;
    switch (page)
    {
    case 0: nav = ui->pb_navHome; side = ui->pb_sideHome; break;
    case 1: nav = ui->pb_navLive; side = ui->pb_sideLive; break;
    case 2: nav = ui->pb_navTV;   side = ui->pb_sideTV;   break;
    case 3: side = ui->pb_sideFav; break;
    case 4: side = ui->pb_sideHistory; break;
    case 5: side = ui->pb_sideLibrary; break;
    case 6: side = ui->pb_sideUpload; break;
    case 7: side = ui->pb_sideSettings; break;
    default: break;
    }
    if (nav != nullptr)
        nav->setChecked(true);
    if (side != nullptr)
        side->setChecked(true);
}

void VideoMenu::onNavHome() { showPage(0); }
void VideoMenu::onNavLive() { showPage(1); }
void VideoMenu::onNavTV() { showPage(2); }
void VideoMenu::onNavFav() { showPage(3); }
void VideoMenu::onNavHistory() { showPage(4); }
void VideoMenu::onNavLibrary() { showPage(5); }
void VideoMenu::onNavUpload() { showPage(6); }
void VideoMenu::onNavSettings() { showPage(7); }

void VideoMenu::showCategory(const QString &code)
{
    loadCategory(code);
}

void VideoMenu::debugHoverFirst()
{
    if (m_homeModel == nullptr || m_homeModel->rowCount() == 0)
        return;
    startHoverPreview(m_homeModel->index(0, 0));
}

void VideoMenu::debugHoverRow(int row)
{
    if (m_homeModel == nullptr || row < 0 || row >= m_homeModel->rowCount())
        return;
    startHoverPreview(m_homeModel->index(row, 0));
}

void VideoMenu::scanFolder(const QString &directory)
{
    scanLibraryDirectory(directory);
}

void VideoMenu::enqueueUpload(const QStringList &paths)
{
    addUploadFiles(paths);
    if (m_uploads != nullptr)
        m_uploads->start();
}

void VideoMenu::onStartLiveStudio()
{
    // 每次开播都要换新凭证：上一场的 used=1，复用会被 on_publish 拒绝。
    // 刷新是异步的，所以先记下"待开窗"，等 pushTicketRefreshed 回来再建窗口，
    // 否则窗口会拿到上一场那个已经作废的地址。
    m_pendingLiveStudio = true;
    NetClient::instance()->refreshPushTicket();
}

void VideoMenu::openLiveStudio(const QString &pushUrl)
{
    // 直播工作室按需创建、关闭即销毁（WA_DeleteOnClose），避免重复实例抢摄像头
    if (m_liveWindow == nullptr)
    {
        m_liveWindow = new LiveWindow(nullptr);
        m_liveWindow->setAttribute(Qt::WA_DeleteOnClose, true);

        connect(m_liveWindow, &LiveWindow::SIG_liveStateChanged, this,
                [this](bool living, const QString &text) {
                    ui->lb_streamStatus->setText(living ? QStringLiteral("推流中") : text);
                });
        connect(m_liveWindow, &QObject::destroyed, this, [this]() {
            m_liveWindow = nullptr;
            ui->lb_streamStatus->setText(QStringLiteral("未推流"));
        });
    }

    if (!pushUrl.isEmpty())
        m_liveWindow->setStreamUrl(pushUrl);

    m_liveWindow->show();
    m_liveWindow->raise();
    m_liveWindow->activateWindow();
}

void VideoMenu::loadSettings()
{
    QSettings settings(QStringLiteral("VideoPro"), QStringLiteral("client"));

    ui->le_rtmpUrl->setText(settings.value(QStringLiteral("live/pushUrl")).toString());
    ui->le_serverIp->setText(settings.value(QStringLiteral("server/host"),
                                            QStringLiteral("127.0.0.1")).toString());
    ui->sb_serverPort->setValue(settings.value(QStringLiteral("server/port"), 9000).toInt());

    const QString quality = settings.value(QStringLiteral("live/quality")).toString();
    const QString fps = settings.value(QStringLiteral("live/fps")).toString();
    if (auto idx = ui->cmb_quality->findText(quality); idx >= 0)
        ui->cmb_quality->setCurrentIndex(idx);
    if (auto idx = ui->cmb_fps->findText(fps); idx >= 0)
        ui->cmb_fps->setCurrentIndex(idx);
    ui->cb_hardware->setChecked(settings.value(QStringLiteral("live/hardware"), false).toBool());
    ui->cb_preciseSeek->setChecked(settings.value(QStringLiteral("live/precise"), false).toBool());

    if (ui->le_rtmpUrl->text().isEmpty())
    {
        // 服务端推流鉴权要求流名以 "_<publishKey>" 结尾（config.ini 的 live/publishKey），
        // 这里默认带上，否则 on_publish 会回 403，客户端表现为"一开播就断"。
        syncLiveUrlWithAccount();
    }
}

void VideoMenu::saveSettings()
{
    QSettings settings(QStringLiteral("VideoPro"), QStringLiteral("client"));

    settings.setValue(QStringLiteral("live/pushUrl"), ui->le_rtmpUrl->text().trimmed());
    settings.setValue(QStringLiteral("server/host"), ui->le_serverIp->text().trimmed());
    settings.setValue(QStringLiteral("server/port"), ui->sb_serverPort->value());
    settings.setValue(QStringLiteral("live/quality"), ui->cmb_quality->currentText());
    settings.setValue(QStringLiteral("live/fps"), ui->cmb_fps->currentText());
    settings.setValue(QStringLiteral("live/hardware"), ui->cb_hardware->isChecked());
    settings.setValue(QStringLiteral("live/precise"), ui->cb_preciseSeek->isChecked());
    settings.sync();

    ui->lb_streamStatus->setText(QStringLiteral("设置已保存"));
}

void VideoMenu::showAvatarMenu()
{
    if (m_avatarMenu == nullptr)
        return;

    const vp::UserInfo user = NetClient::instance()->user();
    m_avatarTitle->setText(user.uid > 0
                           ? QStringLiteral("已登录：%1").arg(
                                 user.nick.isEmpty() ? QStringLiteral("用户") : user.nick)
                           : QStringLiteral("未登录"));
    m_logoutAction->setEnabled(user.uid > 0);
    m_avatarMenu->adjustSize();     // 标题文案刚更新，不重算会把长昵称裁掉

    // 贴在头像下方、右边缘对齐（菜单宽度按当前内容算）
    const QPoint anchor = ui->lb_avatar->mapToGlobal(
                QPoint(0, ui->lb_avatar->height() + 4));
    const int left = anchor.x() + ui->lb_avatar->width() - m_avatarMenu->sizeHint().width();
    m_avatarMenu->popup(QPoint(left, anchor.y()));
}

void VideoMenu::logout()
{
    // 先收起菜单：QMenu 的 triggered 槽在菜单真正关闭之前同步执行，
    // 后面弹确认框/登录框会开嵌套事件循环，菜单会一直挂在对话框上面。
    if (m_avatarMenu != nullptr)
        m_avatarMenu->close();

    if (!NetClient::instance()->isLoggedIn())
        return;                         // 未登录或重复点击

    // 直播中先确认收尾：工作室/推流线程绑定的是当前会话的凭证
    if (m_liveWindow != nullptr)
    {
        if (m_liveWindow->isLiving())
        {
            const auto choice = QMessageBox::question(
                        this, QStringLiteral("退出登录"),
                        QStringLiteral("正在直播，退出登录会结束当前直播，确定退出吗？"),
                        QMessageBox::Yes | QMessageBox::Cancel, QMessageBox::Cancel);
            if (choice != QMessageBox::Yes)
                return;
        }
        m_liveWindow->close();          // WA_DeleteOnClose；closeEvent 负责停播、释放设备
    }
    m_pendingLiveStudio = false;        // 丢掉"等新凭证开工作室"的待办，防止登出后又被弹出来

    // 1) 服务端吊销 token（在线时）+ 清本地会话
    NetClient::instance()->logout();

    // 2) 本机不再保留带一次性凭证的推流地址
    forgetIssuedPushUrl();
    ui->le_rtmpUrl->clear();

    // 3) 清个人页缓存，避免登出后还显示上一个人的收藏/历史；复位到首页
    onSocialList(0, vp::VideoList());
    onSocialList(1, vp::VideoList());
    refreshAccountState();
    showPage(0);

    // 4) 交给 main：关闭主界面 → 弹登录页（与首次启动同一条流程）。
    //    不在这里直接弹登录框：主窗口还开着，会留在后台露出"未登录 + 退出登录"菜单。
    Q_EMIT SIG_logoutRequested();
}

void VideoMenu::resumeAfterLogin()
{
    // 重新登录成功后重新进入主界面：刷新账号态并重载首页
    refreshAccountState();
    showPage(0);
    loadHomeFeed();
}

void VideoMenu::onRelogin()
{
    // 先吊销旧 token 并清本地会话再弹框：如果用户取消，界面应诚实显示"未登录"，而不是留着旧 uid
    NetClient::instance()->logout();
    forgetIssuedPushUrl();
    ui->le_rtmpUrl->clear();
    refreshAccountState();

    loadlogin login(this);
    if (login.exec() == QDialog::Accepted)
    {
        refreshAccountState();
        syncLiveUrlWithAccount(true);
    }

    // 等一帧再请求：此时窗口完成首次布局，delegate 的列宽才算得准
    QTimer::singleShot(0, this, [this]() { loadHomeFeed(); });
}

void VideoMenu::refreshAccountState()
{
    const vp::UserInfo user = NetClient::instance()->user();
    if (user.uid > 0)
    {
        ui->lb_tokenState->setText(QStringLiteral("已登录 uid=%1（%2）")
                                   .arg(user.uid)
                                   .arg(user.nick));
        ui->lb_accountStatus->setText(QStringLiteral("已登录 %1").arg(user.nick));
        ui->lb_user->setText(user.nick);
    }
    else
    {
        ui->lb_tokenState->setText(QStringLiteral("未登录"));
        ui->lb_accountStatus->setText(QStringLiteral("未登录"));
        ui->lb_user->setText(QStringLiteral("未登录"));
    }

    // 设置页显示"实际生效"的地址：命令行 --server 覆盖过 QSettings 时也能看到真值
    ui->le_serverIp->setText(NetClient::instance()->host());
    ui->sb_serverPort->setValue(NetClient::instance()->port());

    ui->lb_netStatus->setText(NetClient::instance()->isOnline()
                              ? QStringLiteral("网络：在线")
                              : QStringLiteral("网络：未连接"));
}

// ---------------------------------------------------------------------------
// 列表：QListView + 自绘 delegate
// ---------------------------------------------------------------------------
namespace {

/// QListView 在 QScrollArea 里不会自动长高，必须显式把高度设成"行数 × 行高"，
/// 否则列表内部又冒出一根滚动条，和外层滚动条打架。
/// contentsSize() 是 protected，所以这里按 gridSize 自己算。
void adjustViewHeight(QListView *view, int gridHeight, int columns)
{
    if (view == nullptr || view->model() == nullptr || columns <= 0)
        return;
    const int rows = (view->model()->rowCount() + columns - 1) / columns;
    const int height = qMax(0, rows * gridHeight);
    view->setMinimumHeight(height);
    view->setMaximumHeight(height);
}

QLabel *makeListHint(QListView *view)
{
    // 不放进 viewport 的布局：QListView 自己管 viewport 的排版，
    // 加了布局的标签会被挤成 0 尺寸（表现为"列表空了但没有任何提示"）。
    // 改成手动铺满 + raise()，由 showListHint() 负责显示/隐藏。
    QLabel *hint = new QLabel(view->viewport());
    hint->setObjectName(QStringLiteral("lb_tableHint"));
    hint->setAlignment(Qt::AlignCenter);
    hint->setAttribute(Qt::WA_TransparentForMouseEvents);
    hint->setStyleSheet(QStringLiteral("color:#9aa0a6;"));
    hint->hide();
    return hint;
}

} // namespace

void VideoMenu::setupCardViews()
{
    m_homeModel = new QStandardItemModel(this);
    m_homeDelegate = new VideoCardDelegate(this);
    m_thumbs = new ThumbnailLoader(this);

    for (QListView *view : {ui->lv_home})
    {
        view->setViewMode(QListView::IconMode);
        // Adjust：不设 gridSize，让 QListView 按 delegate 的 sizeHint 自动换行，
        // 列数由我们通过卡片宽度控制（Fixed + gridSize 会出现"算 3 列只排 2 列"）
        view->setResizeMode(QListView::Adjust);
        view->setWrapping(true);
        view->setFlow(QListView::LeftToRight);
        view->setMovement(QListView::Static);
        view->setSelectionMode(QAbstractItemView::SingleSelection);
        view->setEditTriggers(QAbstractItemView::NoEditTriggers);
        view->setUniformItemSizes(false);
        view->setSpacing(0);
        view->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        view->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        view->setMouseTracking(true);
        view->viewport()->setAutoFillBackground(false);
        // IconMode 的 sizeHint 会随 gridSize 变化，如果让布局参考它就会形成
        // "宽度→列数→sizeHint→宽度" 的循环，最后卡在 2 列。这里强制按可用空间拉伸。
        view->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
        // 列表为空时高度会塌成 0，导致"空状态提示"被裁掉看不见，给个最小高度兜底
        view->setMinimumHeight(220);
        view->setMinimumWidth(0);
        view->installEventFilter(this);
    }

    ui->lv_home->setModel(m_homeModel);
    ui->lv_home->setItemDelegate(m_homeDelegate);

    // 直播页：与首页同一套卡片，靠 RoleLive 画"直播中"角标
    m_liveModel = new QStandardItemModel(this);
    m_liveDelegate = new VideoCardDelegate(this);
    ui->lv_live->setViewMode(QListView::IconMode);
    ui->lv_live->setResizeMode(QListView::Adjust);
    ui->lv_live->setWrapping(true);
    ui->lv_live->setFlow(QListView::LeftToRight);
    ui->lv_live->setMovement(QListView::Static);
    ui->lv_live->setEditTriggers(QAbstractItemView::NoEditTriggers);
    ui->lv_live->setSpacing(0);
    ui->lv_live->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    ui->lv_live->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    ui->lv_live->setMouseTracking(true);
    ui->lv_live->viewport()->setAutoFillBackground(false);
    ui->lv_live->installEventFilter(this);
    ui->lv_live->setModel(m_liveModel);
    ui->lv_live->setItemDelegate(m_liveDelegate);
    m_liveHint = makeListHint(ui->lv_live);
    connect(ui->lv_live, &QListView::doubleClicked, this, &VideoMenu::onCardActivated);
    connect(NetClient::instance(), &NetClient::liveListReceived, this, &VideoMenu::onLiveList);

    // 收藏页没有外层 QScrollArea，让它自己滚动
    m_favModel = new QStandardItemModel(this);
    m_favDelegate = new VideoCardDelegate(this);
    ui->lv_fav->setViewMode(QListView::IconMode);
    ui->lv_fav->setResizeMode(QListView::Adjust);
    ui->lv_fav->setWrapping(true);
    ui->lv_fav->setFlow(QListView::LeftToRight);
    ui->lv_fav->setMovement(QListView::Static);
    ui->lv_fav->setEditTriggers(QAbstractItemView::NoEditTriggers);
    ui->lv_fav->setSpacing(0);
    ui->lv_fav->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    ui->lv_fav->setMouseTracking(true);
    ui->lv_fav->viewport()->setAutoFillBackground(false);
    ui->lv_fav->installEventFilter(this);
    ui->lv_fav->setModel(m_favModel);
    ui->lv_fav->setItemDelegate(m_favDelegate);
    ui->lv_fav->setContextMenuPolicy(Qt::CustomContextMenu);
    m_favHint = makeListHint(ui->lv_fav);

    connect(ui->lv_fav, &QListView::doubleClicked, this, &VideoMenu::onCardActivated);
    connect(ui->lv_fav, &QWidget::customContextMenuRequested, this, &VideoMenu::onFavContextMenu);
    connect(ui->tw_history, &QTableWidget::doubleClicked, this, &VideoMenu::onHistoryActivated);
    ui->tw_history->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(ui->tw_history, &QWidget::customContextMenuRequested, this, &VideoMenu::onHistoryContextMenu);
    connect(NetClient::instance(), &NetClient::historyDeleted, this, [this](qint64) {
        NetClient::instance()->fetchHistoryList(1, 50);
    });
    connect(NetClient::instance(), &NetClient::socialListReceived, this, &VideoMenu::onSocialList);
    // 登录成功后：刷新账号状态 + 把推流地址换成这个账号的（之前这两条连接丢了，
    // 表现为"明明登录了，设置页还显示未登录、地址也还是上一个账号的"）
    // 直播状态推送：登录后连上 /ws/live，开播、下播、人数变化都由服务端主动推
    m_livePush = new LivePushClient(this);
    connect(NetClient::instance(), &NetClient::pushTicketRefreshed, this,
            [this](const vp::UserInfo &user) {
                syncLiveUrlWithAccount(true);
                if (m_pendingLiveStudio && !user.pushUrl.isEmpty())
                {
                    m_pendingLiveStudio = false;
                    openLiveStudio(user.pushUrl);
                }
                else if (m_liveWindow != nullptr && !user.pushUrl.isEmpty())
                {
                    m_liveWindow->setStreamUrl(user.pushUrl);
                }
                ui->le_rtmpUrl->setToolTip(QStringLiteral("凭证到期：%1").arg(user.pushExpireAt));
            });

    connect(m_livePush, &LivePushClient::snapshotReceived, this, &VideoMenu::applyLiveSnapshot);
    connect(m_livePush, &LivePushClient::roomStarted, this, [this](const QJsonObject &room) {
        upsertLiveCard(room, true);
    });
    connect(m_livePush, &LivePushClient::roomStopped, this, &VideoMenu::removeLiveCard);
    connect(m_livePush, &LivePushClient::viewersChanged, this, [this](const QString &name, int viewers) {
        const QString suffix = name + QStringLiteral(".m3u8");
        for (int row = 0; row < m_liveModel->rowCount(); ++row)
        {
            QStandardItem *item = m_liveModel->item(row);
            if (item != nullptr && item->data(VideoCardDelegate::RoleHlsUrl).toString().endsWith(suffix))
            {
                item->setData(viewers, VideoCardDelegate::RoleViews);
                if (ui->lv_live->viewport() != nullptr)
                    ui->lv_live->viewport()->update();
                break;
            }
        }
    });
    connect(m_livePush, &LivePushClient::authRejected, this, [this]() {
        // token 失效：不再自动重连，提示用户重新登录
        ui->lb_streamStatus->setText(QStringLiteral("登录已过期，直播推送已停止"));
        showListHint(ui->lv_live, QStringLiteral("登录已过期，请重新登录后查看直播"), false);
    });

    connect(m_livePush, &LivePushClient::connectionChanged, this, [this](bool online) {
        // 断线时把兜底轮询提上来，别让广场停在旧状态
        if (m_liveTimer != nullptr)
            m_liveTimer->setInterval(online ? 60000 : 10000);
    });

    connect(NetClient::instance(), &NetClient::loginSucceeded, this, &VideoMenu::refreshAccountState);
    connect(NetClient::instance(), &NetClient::loginSucceeded,
            this, [this](const vp::UserInfo &user) {
                syncLiveUrlWithAccount(true);
                // 推送需要 token：连 ws://<服务器>:8082/ws/live
                if (m_livePush != nullptr)
                    m_livePush->connectToServer(NetClient::instance()->host(), 8082, user.token);
            });

    m_homeHint = makeListHint(ui->lv_home);

    ui->lv_home->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(ui->lv_home, &QListView::doubleClicked, this, &VideoMenu::onCardActivated);
    connect(ui->lv_home, &QWidget::customContextMenuRequested, this, &VideoMenu::onHomeContextMenu);
    connect(ui->lw_tvChannel, &QListWidget::itemClicked, this, [this](QListWidgetItem *item) {
        if (item == nullptr)
            return;
        const QString url = item->data(VideoCardDelegate::RoleHlsUrl).toString();
        if (url.isEmpty())
            return;
        ui->lb_tvNow->setText(QStringLiteral("正在播放：%1").arg(item->text()));
        auto *dialog = new Dialog(this);
        dialog->setAttribute(Qt::WA_DeleteOnClose);
        dialog->playMedia(url, item->text());
        dialog->show();
    });

    connect(ui->pb_search, &QPushButton::clicked, this, &VideoMenu::onSearch);
    connect(ui->le_search, &QLineEdit::returnPressed, this, &VideoMenu::onSearch);

    NetClient *net = NetClient::instance();
    connect(net, &NetClient::videoListReceived, this, &VideoMenu::onVideoListReceived);
    connect(net, &NetClient::videoListFailed, this, &VideoMenu::onVideoListFailed);

    // 封面到达后回填到模型；用 URL 反查行，避免依赖下载顺序。
    // 注意：首页/收藏/直播三个列表都会请求封面，必须都回填，
    // 否则收藏页会一直显示渐变占位（之前只回填了 m_homeModel）。
    connect(m_thumbs, &ThumbnailLoader::ready, this,
            [this](const QString &url, const QPixmap &pixmap) {
                if (pixmap.isNull())
                    return;
                const QList<QStandardItemModel *> models = { m_homeModel, m_favModel, m_liveModel };
                for (QStandardItemModel *model : models)
                {
                    if (model == nullptr)
                        continue;
                    for (int row = 0; row < model->rowCount(); ++row)
                    {
                        QStandardItem *item = model->item(row);
                        if (item != nullptr
                                && item->data(VideoCardDelegate::RoleCoverUrl).toString() == url)
                            item->setData(pixmap, VideoCardDelegate::RolePixmap);
                    }
                }
            });

    // 滚到接近底部就取下一页；m_homeTotal 是服务端给的总数，取完了不再请求
    if (QScrollBar *bar = ui->sa_home->verticalScrollBar())
    {
        connect(bar, &QScrollBar::valueChanged, this, [this, bar](int value) {
            if (m_homePage <= 0 || m_homeModel->rowCount() >= m_homeTotal)
                return;
            if (value < bar->maximum() - 48)
                return;
            NetClient::instance()->fetchVideoList(m_homePage + 1, 12, m_keyword, m_category);
        });
    }
}

void VideoMenu::relayoutCards(const QListView *view, VideoCardDelegate *delegate,
                              int minColumns, int maxColumns, bool fitHeight)
{
    if (view == nullptr || delegate == nullptr)
        return;

    QListView *list = const_cast<QListView *>(view);
    const int viewWidth = list->viewport()->width();
    if (viewWidth <= 0)
        return;

    int columns = (viewWidth + theme::kCardGap) / (theme::kMinCardW + theme::kCardGap);
    columns = qBound(minColumns, columns, maxColumns);

    // 把宽度均分成 columns 个槽位，间距算在槽位里（spacing 归零）。
    // 如果既设 spacing 又让卡片占满槽位，每个 item 会多占一个间距，最后一列就被挤到下一行。
    // 减 1px：QListView 判断"放得下"用的是 x + slot < viewportWidth，
    // 正好等于宽度时会被判成放不下、直接换行（这就是之前算 3 列只排 2 列的原因）
    const int slotWidth = (viewWidth - 1) / columns;
    const int cardHeight = VideoCardDelegate::cardHeightFor(slotWidth - theme::kCardGap);

    delegate->setSlotWidth(slotWidth);
    list->setSpacing(0);
    list->setGridSize(QSize());

    // QListView 会缓存第一次拿到的 item 尺寸；列数变了必须 reset 才能重新取。
    const int previousColumns = list->property("cardColumns").toInt();
    list->setProperty("cardColumns", columns);
    if (previousColumns != columns)
        list->reset();
    else
        list->doItemsLayout();

    // 收藏页在普通布局里（没有外层 QScrollArea），高度交给布局，自己滚动
    if (fitHeight)
    {
        adjustViewHeight(list, cardHeight + theme::kCardGap, columns);
        // 空列表时 adjustViewHeight 会把高度算成 0，空状态提示就没地方显示；
        // 这里给一个最小高度，保证"暂无视频"这句提示能露出来
        if (list->model() == nullptr || list->model()->rowCount() == 0)
            list->setFixedHeight(220);
    }




}

void VideoMenu::appendVideos(QStandardItemModel *model, const vp::VideoList &items,
                             bool replace)
{
    if (model == nullptr)
        return;

    if (replace)
        model->clear();

    for (const vp::VideoItem &video : items)
    {
        auto *item = new QStandardItem;
        item->setEditable(false);
        item->setData(video.title, VideoCardDelegate::RoleTitle);
        item->setData(video.cover, VideoCardDelegate::RoleCoverUrl);
        item->setData(video.duration, VideoCardDelegate::RoleDuration);
        item->setData(video.views, VideoCardDelegate::RoleViews);
        item->setData(video.author, VideoCardDelegate::RoleAuthor);
        item->setData(video.id, VideoCardDelegate::RoleVid);
        item->setData(video.hlsUrl, VideoCardDelegate::RoleHlsUrl);
        item->setData(video.live, VideoCardDelegate::RoleLive);
        item->setData(video.ownerUid, VideoCardDelegate::RoleOwnerUid);
        item->setData(video.category, VideoCardDelegate::RoleCategory);
        item->setData(video.description, VideoCardDelegate::RoleDescription);
        item->setData(video.downloadUrl, VideoCardDelegate::RoleDownloadUrl);
        model->appendRow(item);

        if (!video.cover.isEmpty())
            m_thumbs->request(video.cover);
    }

    // 行数变了要重算高度，否则外层滚动条的范围不会更新，滚到底也触发不了分页
    relayoutCards(ui->lv_home, m_homeDelegate, 2, 4);
}

void VideoMenu::showListHint(QListView *view, const QString &text, bool visible)
{
    QLabel *hint = (view == ui->lv_home) ? m_homeHint
                 : (view == ui->lv_fav) ? m_favHint
                 : m_liveHint;
    if (hint == nullptr)
        return;
    if (!text.isEmpty())
        hint->setText(text);

    // 每次显示都重新铺满 viewport 并置顶，否则会被列表项或滚动区盖住
    hint->setGeometry(view->viewport()->rect());
    hint->raise();
    hint->setVisible(visible);
}

void VideoMenu::loadHomeFeed(const QString &keyword)
{
    m_keyword = keyword;
    m_homePage = 0;
    m_homeTotal = 0;
    ui->pb_search->setEnabled(false);
    showListHint(ui->lv_home, QStringLiteral("加载中…"), true);

    if (keyword.isEmpty())
    {
        // 没有搜索词时首页就是"推荐位"，不再拉整库最新
        loadCategory(QString());
        ui->pb_search->setEnabled(true);
        return;
    }

    m_category.clear();
    updateCategoryButtons();
    clearPreviews();
    NetClient::instance()->fetchVideoList(1, 12, keyword);
}

void VideoMenu::onVideoListReceived(int page, int total, const vp::VideoList &items)
{
    // 失败任务面板用的也是列表命令，先按标记分流
    if (m_expectingFailures)
    {
        m_expectingFailures = false;
        fillFailedTasks(items);
        return;
    }

    // 电视页与首页共用同一条命令，靠一个标记区分回包归属
    if (m_expectingTv)
    {
        m_expectingTv = false;
        ui->lw_tvChannel->clear();
        for (const vp::VideoItem &video : items)
        {
            auto *item = new QListWidgetItem(video.title);
            item->setData(VideoCardDelegate::RoleHlsUrl, video.hlsUrl);
            item->setData(VideoCardDelegate::RoleVid, video.id);
            ui->lw_tvChannel->addItem(item);
        }
        ui->lb_tvHint->setText(items.isEmpty() ? QStringLiteral("暂无频道")
                                               : QStringLiteral("选中左侧频道开始播放"));
        return;
    }

    ui->pb_search->setEnabled(true);
    m_homePage = page;
    m_homeTotal = total;
    appendVideos(m_homeModel, items, page == 1);

    if (m_homeModel->rowCount() == 0)
    {
        showListHint(ui->lv_home,
                     m_keyword.isEmpty()
                     ? QStringLiteral("这里还没有内容")
                     : QStringLiteral("没有找到「%1」相关视频").arg(m_keyword),
                     true);
    }
    else
    {
        showListHint(ui->lv_home, QString(), false);
    }
}

void VideoMenu::onVideoListFailed(int, const QString &message)
{
    ui->pb_search->setEnabled(true);
    if (m_homeModel->rowCount() == 0)
        showListHint(ui->lv_home, QStringLiteral("加载失败：%1").arg(message), true);
}

void VideoMenu::onSearch()
{
    const QString keyword = ui->le_search->text().trimmed();
    showPage(0);
    loadHomeFeed(keyword);
}

void VideoMenu::onCardActivated(const QModelIndex &index)
{
    if (!index.isValid())
        return;

    const QString url = index.data(VideoCardDelegate::RoleHlsUrl).toString();
    if (url.isEmpty())
    {
        QMessageBox::information(this, QStringLiteral("提示"),
                                 QStringLiteral("该视频暂不可播放"));
        return;
    }

    auto *dialog = new Dialog(this);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->playMedia(url, index.data(VideoCardDelegate::RoleTitle).toString());
    dialog->show();

    // 直播间：进房上报人数，关窗退房；结束后列表立即刷新，卡片随之消失
    if (index.data(VideoCardDelegate::RoleLive).toBool())
    {
        const QString streamName = QFileInfo(QUrl(url).path()).completeBaseName();
        NetClient::instance()->liveJoin(streamName);
        connect(dialog, &QObject::destroyed, this, [this, streamName]() {
            NetClient::instance()->liveLeave(streamName);
            if (ui->st_content->currentWidget() == ui->page_live)
                QTimer::singleShot(300, this, [this]() { NetClient::instance()->fetchLiveList(); });
        });
        return;      // 直播没有 vid，不走"播放计数/观看历史"那套
    }

    const qint64 vid = index.data(VideoCardDelegate::RoleVid).toLongLong();
    if (vid > 0)
    {
        // 播放即计入观看次数；服务端回包后只更新这一张卡片的数字，不整页刷新
        NetClient::instance()->reportView(vid);
        // 立刻落一条观看历史（position=0 → 列表显示"刚开始"），关窗时再回写真实进度
        NetClient::instance()->reportHistory(vid, 0);
        connect(dialog, &Dialog::SIG_closed, this, [this, vid](int seconds) {
            NetClient::instance()->reportHistory(vid, seconds);
            if (ui->st_content->currentWidget() == ui->page_history)
                QTimer::singleShot(400, this, [this]() { NetClient::instance()->fetchHistoryList(1, 50); });
        });
    }
}

void VideoMenu::loadTvChannels()
{
    // .ui 里留了一段静态的"正在播出"文案，接真数据后要清掉，否则和 lb_tvHint 重复
    ui->lb_tvNow->setText(QStringLiteral("未选择频道"));
    m_expectingTv = true;
    NetClient::instance()->fetchVideoList(1, 50, QString(), QStringLiteral("tv"));
}

// ---------------------------------------------------------------------------
// 上传：拖拽 + 队列
// ---------------------------------------------------------------------------
void VideoMenu::dragEnterEvent(QDragEnterEvent *event)
{
    if (event->mimeData()->hasUrls())
    {
        for (const QUrl &url : event->mimeData()->urls())
        {
            if (url.isLocalFile())
            {
                event->acceptProposedAction();
                return;
            }
        }
    }
    event->ignore();
}

void VideoMenu::dropEvent(QDropEvent *event)
{
    QStringList paths;
    for (const QUrl &url : event->mimeData()->urls())
    {
        if (url.isLocalFile())
            paths << url.toLocalFile();
    }
    if (!paths.isEmpty())
    {
        addUploadFiles(paths);
        event->acceptProposedAction();
    }
}

void VideoMenu::addUploadFiles(const QStringList &paths)
{
    if (m_uploads == nullptr)
        return;

    // 分类是必填项：没选就先跳到上传页并提示，绝不默认塞一个分类进去
    const QString category = selectedUploadCategory();
    if (category.isEmpty())
    {
        showPage(6);
        QMessageBox::information(this, QStringLiteral("请选择分类"),
                                 QStringLiteral("上传前请先在「上传分类」里选择动画/知识/音乐/游戏/科技/娱乐。"));
        if (m_uploadCategory != nullptr)
            m_uploadCategory->setFocus();
        return;
    }

    const int added = m_uploads->addFiles(paths, category);
    if (added <= 0)
    {
        // 之前这里静默 return：同一路径的旧任务（哪怕已完成）会挡住重新入队，
        // 用户点了/拖了文件却没有任何反应，看起来就是“传过一次就再也传不了”。
        QMessageBox::information(this, QStringLiteral("未加入上传队列"),
                                 QStringLiteral("选中的文件正在上传队列里（等待中 / 上传中 / 转码中），\n"
                                                "请等它结束或先取消后再试；也请确认选的是有效的视频文件。"));
        return;
    }

    showPage(6);                 // 直接跳到上传页，让用户看到队列
    syncUploadButtons();
}

void VideoMenu::refreshUploadRow(int index)
{
    if (m_uploads == nullptr)
        return;

    for (int row = 0; row < ui->tw_upload->rowCount(); ++row)
    {
        QTableWidgetItem *item = ui->tw_upload->item(row, 0);
        if (item == nullptr || item->data(Qt::UserRole).toInt() != index)
            continue;
        if (auto *cell = ui->tw_upload->item(row, 2))
            cell->setText(m_uploads->stateText(index));
        break;
    }
}

void VideoMenu::syncUploadButtons()
{
    if (m_uploads == nullptr)
        return;

    const bool busy = m_uploads->isBusy();
    ui->pb_startUpload->setEnabled(!busy);
    ui->pb_cancelUpload->setEnabled(busy || m_uploads->hasPending());
}

// ---------------------------------------------------------------------------
// 收藏与观看历史
// ---------------------------------------------------------------------------
void VideoMenu::onSocialList(int kind, const vp::VideoList &items)
{
    if (kind == 0)
    {
        m_favModel->clear();
        for (const vp::VideoItem &video : items)
        {
            auto *item = new QStandardItem;
            item->setEditable(false);
            item->setData(video.title, VideoCardDelegate::RoleTitle);
            item->setData(video.cover, VideoCardDelegate::RoleCoverUrl);
            item->setData(video.duration, VideoCardDelegate::RoleDuration);
            item->setData(video.views, VideoCardDelegate::RoleViews);
            item->setData(video.author, VideoCardDelegate::RoleAuthor);
            item->setData(video.id, VideoCardDelegate::RoleVid);
            item->setData(video.hlsUrl, VideoCardDelegate::RoleHlsUrl);
            // 收藏页要用和首页一样的卡片：缩略图、分类、简介、下载地址、归属都要带上
            item->setData(video.category, VideoCardDelegate::RoleCategory);
            item->setData(video.description, VideoCardDelegate::RoleDescription);
            item->setData(video.downloadUrl, VideoCardDelegate::RoleDownloadUrl);
            item->setData(video.ownerUid, VideoCardDelegate::RoleOwnerUid);
            m_favModel->appendRow(item);
            if (!video.cover.isEmpty())
                m_thumbs->request(video.cover);
        }

        relayoutCards(ui->lv_fav, m_favDelegate, 2, 4, false);
        showListHint(ui->lv_fav,
                     QStringLiteral("还没有收藏，在首页卡片上右键「收藏」即可"),
                     m_favModel->rowCount() == 0);
        return;
    }

    // kind == 1：观看历史填表格
    ui->tw_history->setRowCount(0);
    for (const vp::VideoItem &video : items)
    {
        const int row = ui->tw_history->rowCount();
        ui->tw_history->insertRow(row);

        auto *titleItem = new QTableWidgetItem(video.title);
        titleItem->setData(Qt::UserRole, video.id);
        titleItem->setData(Qt::UserRole + 1, video.hlsUrl);
        titleItem->setData(Qt::UserRole + 2, video.position);
        ui->tw_history->setItem(row, 0, titleItem);

        const int percent = video.duration > 0 ? qMin(100, video.position * 100 / video.duration) : 0;
        ui->tw_history->setItem(row, 1, new QTableWidgetItem(
                percent > 0 ? QStringLiteral("已看 %1%").arg(percent) : QStringLiteral("刚开始")));
        ui->tw_history->setItem(row, 2, new QTableWidgetItem(video.createdAt));
    }
    showListHint(ui->lv_home, QString(), false);
}

void VideoMenu::onFavContextMenu(const QPoint &pos)
{
    const QModelIndex index = ui->lv_fav->indexAt(pos);
    if (!index.isValid())
        return;

    QMenu menu(this);
    QAction *playAction = menu.addAction(QStringLiteral("播放"));
    QAction *downloadAction = menu.addAction(QStringLiteral("下载源文件"));
    downloadAction->setEnabled(!index.data(VideoCardDelegate::RoleDownloadUrl).toString().isEmpty());
    menu.addSeparator();
    QAction *removeAction = menu.addAction(QStringLiteral("取消收藏"));

    QAction *chosen = menu.exec(ui->lv_fav->viewport()->mapToGlobal(pos));
    if (chosen == nullptr)
        return;

    if (chosen == playAction)
    {
        onCardActivated(index);
        return;
    }
    if (chosen == downloadAction)
    {
        QDesktopServices::openUrl(QUrl(index.data(VideoCardDelegate::RoleDownloadUrl).toString()));
        return;
    }
    if (chosen != removeAction)
        return;

    const qint64 vid = index.data(VideoCardDelegate::RoleVid).toLongLong();
    NetClient::instance()->toggleFav(vid);

    // 服务端是异步回包，稍等一下再刷，避免刷得太早拿到的还是旧列表
    QTimer::singleShot(400, this, [this]() { NetClient::instance()->fetchFavList(1, 50); });
}

void VideoMenu::onHistoryActivated(const QModelIndex &index)
{
    if (!index.isValid())
        return;

    QTableWidgetItem *item = ui->tw_history->item(index.row(), 0);
    if (item == nullptr)
        return;

    const QString url = item->data(Qt::UserRole + 1).toString();
    if (url.isEmpty())
        return;

    const qint64 vid = item->data(Qt::UserRole).toLongLong();
    const int position = item->data(Qt::UserRole + 2).toInt();

    auto *dialog = new Dialog(this);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->playMedia(url, item->text(), position);

    // 关闭时把进度存回去，下次还能接着看
    connect(dialog, &Dialog::SIG_closed, this, [vid](int seconds) {
        NetClient::instance()->reportHistory(vid, seconds);
    });
    dialog->show();
}

void VideoMenu::onHomeContextMenu(const QPoint &pos)
{
    const QModelIndex index = ui->lv_home->indexAt(pos);
    if (!index.isValid())
        return;

    const qint64 vid = index.data(VideoCardDelegate::RoleVid).toLongLong();
    if (vid <= 0)
        return;

    // 只有自己上传的才允许编辑/删除：服务端同样会校验，这里只是提前把入口禁掉，
    // 免得用户点了才收到"视频不存在"的提示
    const qint64 ownerUid = index.data(VideoCardDelegate::RoleOwnerUid).toLongLong();
    const bool mine = (ownerUid == 0 || ownerUid == NetClient::instance()->user().uid);

    QMenu menu(this);
    QAction *favAction = menu.addAction(QStringLiteral("收藏 / 取消收藏"));
    menu.addSeparator();
    QAction *editAction = menu.addAction(QStringLiteral("编辑信息（标题/分类/简介）"));
    editAction->setEnabled(mine);
    QAction *downloadAction = menu.addAction(QStringLiteral("下载源文件"));
    downloadAction->setEnabled(!index.data(VideoCardDelegate::RoleDownloadUrl).toString().isEmpty());
    menu.addSeparator();
    QAction *recodeAction = menu.addAction(QStringLiteral("重新转码（精确跳转）"));
    recodeAction->setEnabled(mine);
    recodeAction->setToolTip(QStringLiteral("重编码成 2 秒关键帧，拖动跳转更准；耗 CPU、需等待"));
    QAction *deleteAction = menu.addAction(QStringLiteral("删除视频"));
    deleteAction->setEnabled(mine);
    if (!mine)
    {
        editAction->setToolTip(QStringLiteral("只能编辑自己上传的视频"));
        deleteAction->setToolTip(QStringLiteral("只能删除自己上传的视频"));
    }

    QAction *chosen = menu.exec(ui->lv_home->viewport()->mapToGlobal(pos));
    if (chosen == nullptr)
        return;

    if (chosen == favAction)
    {
        NetClient::instance()->toggleFav(vid);
        return;
    }
    if (chosen == downloadAction)
    {
        const QString url = index.data(VideoCardDelegate::RoleDownloadUrl).toString();
        if (!url.isEmpty())
            QDesktopServices::openUrl(QUrl(url));
        return;
    }
    if (chosen == recodeAction)
    {
        if (QMessageBox::question(this, QStringLiteral("重新转码"),
                                  QStringLiteral("将重新编码「%1」以支持精确跳转。\n"
                                                 "1080p 视频可能要几分钟，期间不可播放。继续吗？")
                .arg(index.data(VideoCardDelegate::RoleTitle).toString())) != QMessageBox::Yes)
            return;
        NetClient::instance()->retryVideo(vid, true);
        return;
    }

    if (chosen == deleteAction)
    {
        const QString title = index.data(VideoCardDelegate::RoleTitle).toString();
        if (QMessageBox::question(this, QStringLiteral("删除视频"),
                                  QStringLiteral("确定删除「%1」吗？\n切片、源文件和封面会一起清掉，不可恢复。").arg(title))
                != QMessageBox::Yes)
            return;
        NetClient::instance()->deleteVideo(vid);
        return;
    }
    if (chosen == editAction)
        editVideoAt(index);
}

void VideoMenu::editVideoAt(const QModelIndex &index)
{
    const qint64 vid = index.data(VideoCardDelegate::RoleVid).toLongLong();
    if (vid <= 0)
        return;

    // 编辑对话框用代码搭：字段少，没必要为它单独做一个 .ui
    QDialog dialog(this);
    dialog.setWindowTitle(QStringLiteral("编辑视频 #%1").arg(vid));
    dialog.setMinimumWidth(420);

    auto *layout = new QVBoxLayout(&dialog);
    auto *form = new QFormLayout;

    auto *titleEdit = new QLineEdit(index.data(VideoCardDelegate::RoleTitle).toString(), &dialog);
    titleEdit->setMaxLength(128);

    auto *categoryBox = new QComboBox(&dialog);
    const QList<QPair<QString, QString>> cats = {
        { QStringLiteral("动画"), QStringLiteral("animation") },
        { QStringLiteral("知识"), QStringLiteral("knowledge") },
        { QStringLiteral("音乐"), QStringLiteral("music") },
        { QStringLiteral("游戏"), QStringLiteral("game") },
        { QStringLiteral("科技"), QStringLiteral("tech") },
        { QStringLiteral("娱乐"), QStringLiteral("entertainment") }
    };
    const QString currentCategory = index.data(VideoCardDelegate::RoleCategory).toString();
    for (const QPair<QString, QString> &cat : cats)
        categoryBox->addItem(cat.first, cat.second);
    const int catIndex = categoryBox->findData(currentCategory);
    if (catIndex >= 0)
        categoryBox->setCurrentIndex(catIndex);

    auto *descEdit = new QPlainTextEdit(index.data(VideoCardDelegate::RoleDescription).toString(), &dialog);
    descEdit->setFixedHeight(90);
    descEdit->setPlaceholderText(QStringLiteral("一句话简介，最多 512 字"));

    auto *statusBox = new QComboBox(&dialog);
    statusBox->addItem(QStringLiteral("上架（可播放）"), 1);
    statusBox->addItem(QStringLiteral("下架（不展示）"), 0);

    form->addRow(QStringLiteral("标题"), titleEdit);
    form->addRow(QStringLiteral("分类"), categoryBox);
    form->addRow(QStringLiteral("简介"), descEdit);
    form->addRow(QStringLiteral("状态"), statusBox);
    layout->addLayout(form);

    auto *buttons = new QHBoxLayout;
    buttons->addStretch(1);
    auto *cancel = new QPushButton(QStringLiteral("取消"), &dialog);
    auto *save = new QPushButton(QStringLiteral("保存"), &dialog);
    save->setDefault(true);
    buttons->addWidget(cancel);
    buttons->addWidget(save);
    layout->addLayout(buttons);

    connect(cancel, &QPushButton::clicked, &dialog, &QDialog::reject);
    connect(save, &QPushButton::clicked, &dialog, &QDialog::accept);

    if (dialog.exec() != QDialog::Accepted)
        return;

    const QString title = titleEdit->text().trimmed();
    if (title.isEmpty())
    {
        QMessageBox::warning(this, QStringLiteral("不能为空"), QStringLiteral("标题不能为空"));
        return;
    }

    NetClient::instance()->updateVideo(vid, title, categoryBox->currentData().toString(),
                                       descEdit->toPlainText().trimmed(),
                                       statusBox->currentData().toInt());
}

// ---------------------------------------------------------------------------
// 本地媒体库
// ---------------------------------------------------------------------------
namespace {

QString durationText(int seconds)
{
    if (seconds <= 0)
        return QStringLiteral("--");
    if (seconds >= 3600)
        return QStringLiteral("%1:%2:%3").arg(seconds / 3600)
                .arg((seconds / 60) % 60, 2, 10, QLatin1Char('0'))
                .arg(seconds % 60, 2, 10, QLatin1Char('0'));
    return QStringLiteral("%1:%2").arg(seconds / 60).arg(seconds % 60, 2, 10, QLatin1Char('0'));
}

QString sizeText(qint64 bytes)
{
    if (bytes >= 1024LL * 1024 * 1024)
        return QStringLiteral("%1 GB").arg(double(bytes) / 1024.0 / 1024.0 / 1024.0, 0, 'f', 2);
    return QStringLiteral("%1 MB").arg(double(bytes) / 1024.0 / 1024.0, 0, 'f', 1);
}

} // namespace

void VideoMenu::refreshLibraryTable()
{
    if (m_library == nullptr)
        return;

    ui->tw_library->setRowCount(0);
    for (const LocalVideo &video : m_library->list())
    {
        const int row = ui->tw_library->rowCount();
        ui->tw_library->insertRow(row);

        auto *nameItem = new QTableWidgetItem(video.title);
        nameItem->setData(Qt::UserRole, video.path);
        nameItem->setToolTip(video.path);
        ui->tw_library->setItem(row, 0, nameItem);

        ui->tw_library->setItem(row, 1, new QTableWidgetItem(durationText(video.duration)));
        ui->tw_library->setItem(row, 2, new QTableWidgetItem(sizeText(video.size)));
        ui->tw_library->setItem(row, 3, new QTableWidgetItem(
                QDateTime::fromSecsSinceEpoch(video.mtime).toString(QStringLiteral("yyyy-MM-dd HH:mm"))));
    }
}

void VideoMenu::addLocalFiles(const QStringList &paths)
{
    if (m_library == nullptr)
        return;

    for (const QString &path : paths)
    {
        const QFileInfo info(path);
        if (!info.isFile())
            continue;

        LocalVideo video;
        video.path = path;
        video.title = info.completeBaseName();
        video.size = info.size();
        video.mtime = info.lastModified().toSecsSinceEpoch();
        video.duration = ScanThread::probeDurationPublic(path);
        m_library->upsert(video);
    }
    refreshLibraryTable();
}

void VideoMenu::scanLibraryDirectory(const QString &directory)
{
    if (m_library == nullptr || m_scanner != nullptr)
        return;

    m_scanAdded = 0;
    m_scanner = new ScanThread(directory, this);
    ui->pb_scanDir->setEnabled(false);
    ui->pb_scanDir->setText(QStringLiteral("扫描中…"));

    connect(m_scanner, &ScanThread::found, this, [this](const LocalVideo &video) {
        if (m_library->contains(video.path))
            return;    // 已经在库里，跳过（不做全量重扫）
        m_library->upsert(video);
        ++m_scanAdded;
        refreshLibraryTable();
    });

    connect(m_scanner, &ScanThread::scanFinished, this, [this](int added, int) {
        refreshLibraryTable();
        ui->pb_scanDir->setEnabled(true);
        ui->pb_scanDir->setText(QStringLiteral("扫描目录"));
        m_scanner->deleteLater();
        m_scanner = nullptr;
        Q_UNUSED(added)
        ui->lb_streamStatus->setText(QStringLiteral("扫描完成，新增 %1 个").arg(m_scanAdded));
    });

    m_scanner->start();
}

void VideoMenu::onLiveList(const vp::VideoList &items)
{
    m_liveModel->clear();
    for (const vp::VideoItem &video : items)
    {
        auto *item = new QStandardItem;
        item->setEditable(false);
        item->setData(video.title, VideoCardDelegate::RoleTitle);
        item->setData(video.author, VideoCardDelegate::RoleAuthor);
        item->setData(video.hlsUrl, VideoCardDelegate::RoleHlsUrl);
        item->setData(video.views, VideoCardDelegate::RoleViews);      // 观看人数
        item->setData(video.id, VideoCardDelegate::RoleOwnerUid);      // 主播 uid
        item->setData(true, VideoCardDelegate::RoleLive);
        m_liveModel->appendRow(item);
    }

    relayoutCards(ui->lv_live, m_liveDelegate, 2, 4);
    showListHint(ui->lv_live,
                 QStringLiteral("当前没人直播，点右上角「我要开播」开始"),
                 m_liveModel->rowCount() == 0);
}

// ---------------------------------------------------------------------------
// 分类 / 推荐 / 悬停预览
// ---------------------------------------------------------------------------

void VideoMenu::setupUploadCategory()
{
    // 在「上传管理」页顶部插一条分类选择栏。
    // 用代码建控件而不是改 .ui，是为了让分类清单和下面的映射表只存在一处。
    auto *layout = qobject_cast<QVBoxLayout *>(ui->page_upload->layout());
    if (layout == nullptr)
        return;

    auto *bar = new QWidget(ui->page_upload);
    auto *row = new QHBoxLayout(bar);
    row->setContentsMargins(0, 0, 0, 0);
    row->setSpacing(8);

    auto *label = new QLabel(QStringLiteral("上传分类："), bar);
    label->setObjectName(QStringLiteral("lb_uploadCategory"));

    m_uploadCategory = new QComboBox(bar);
    m_uploadCategory->setObjectName(QStringLiteral("cb_uploadCategory"));
    m_uploadCategory->setMinimumWidth(160);
    m_uploadCategory->addItem(QStringLiteral("请选择分类…"), QString());   // 占位项，data 为空

    const QList<QPair<QString, QString>> cats = {
        { QStringLiteral("动画"), QStringLiteral("animation") },
        { QStringLiteral("知识"), QStringLiteral("knowledge") },
        { QStringLiteral("音乐"), QStringLiteral("music") },
        { QStringLiteral("游戏"), QStringLiteral("game") },
        { QStringLiteral("科技"), QStringLiteral("tech") },
        { QStringLiteral("娱乐"), QStringLiteral("entertainment") }
    };
    for (const QPair<QString, QString> &cat : cats)
        m_uploadCategory->addItem(cat.first, cat.second);

    auto *hint = new QLabel(QStringLiteral("（必选，决定文件落到服务器哪个分类目录）"), bar);
    hint->setStyleSheet(QStringLiteral("color:#8a8f99;"));

    m_failButton = new QPushButton(QStringLiteral("转码失败任务"), bar);
    m_failButton->setObjectName(QStringLiteral("pb_failedTasks"));
    connect(m_failButton, &QPushButton::clicked, this, &VideoMenu::showFailedTasks);

    row->addWidget(label);
    row->addWidget(m_uploadCategory);
    row->addWidget(hint);
    row->addStretch(1);
    row->addWidget(m_failButton);

    layout->insertWidget(0, bar);
}

QString VideoMenu::selectedUploadCategory() const
{
    if (m_uploadCategory == nullptr)
        return QString();
    return m_uploadCategory->currentData().toString();
}

void VideoMenu::onCategoryClicked()
{
    auto *button = qobject_cast<QPushButton *>(sender());
    if (button == nullptr)
        return;

    QString code;
    if (button == ui->pb_catAnime)
        code = QStringLiteral("animation");
    else if (button == ui->pb_catKnowledge)
        code = QStringLiteral("knowledge");
    else if (button == ui->pb_catMusic)
        code = QStringLiteral("music");
    else if (button == ui->pb_catGame)
        code = QStringLiteral("game");
    else if (button == ui->pb_catTech)
        code = QStringLiteral("tech");
    else if (button == ui->pb_catEntertainment)
        code = QStringLiteral("entertainment");

    loadCategory(code);
}

void VideoMenu::loadCategory(const QString &code)
{
    m_category = code;
    m_keyword.clear();
    m_homePage = 0;
    m_homeTotal = 0;
    clearPreviews();
    updateCategoryButtons();

    if (code.isEmpty())
    {
        loadRecommend();
        return;
    }

    showListHint(ui->lv_home, QStringLiteral("加载中…"), true);
    NetClient::instance()->fetchVideoList(1, 30, QString(), code);
}

void VideoMenu::loadRecommend()
{
    showListHint(ui->lv_home, QStringLiteral("正在挑一批新推荐…"), true);
    NetClient::instance()->fetchRecommend(m_lastRecommend, 6);
}

void VideoMenu::onRefreshRecommend()
{
    // 推荐位刷新 = 换一批；分类页刷新 = 重新拉这个分类（保持按钮语义一致）
    if (m_category.isEmpty())
        loadRecommend();
    else
        loadCategory(m_category);
}

void VideoMenu::onRecommendReceived(const vp::VideoList &items)
{
    // 推荐固定一批 6 条：整体替换，不留上一批的卡片
    clearPreviews();
    m_lastRecommend.clear();
    for (const vp::VideoItem &video : items)
        m_lastRecommend.append(video.id);

    appendVideos(m_homeModel, items, true);
    m_homePage = 1;
    m_homeTotal = items.size();

    if (items.isEmpty())
        showListHint(ui->lv_home, QStringLiteral("还没有可推荐的视频，先去上传几个吧"), true);
    else
        showListHint(ui->lv_home, QString(), false);

    relayoutCards(ui->lv_home, m_homeDelegate, 2, 4);
    updateCategoryButtons();
}

void VideoMenu::updateCategoryButtons()
{
    // 选中态跟着 m_category 走，避免"点了分类但按钮还停在推荐"
    const QList<QPair<QPushButton *, QString>> map = {
        { ui->pb_catRec,           QString() },
        { ui->pb_catAnime,         QStringLiteral("animation") },
        { ui->pb_catKnowledge,     QStringLiteral("knowledge") },
        { ui->pb_catMusic,         QStringLiteral("music") },
        { ui->pb_catGame,          QStringLiteral("game") },
        { ui->pb_catTech,          QStringLiteral("tech") },
        { ui->pb_catEntertainment, QStringLiteral("entertainment") }
    };
    for (const QPair<QPushButton *, QString> &entry : map)
    {
        if (entry.first != nullptr)
            entry.first->setChecked(entry.second == m_category);
    }

    // 刷新按钮只在推荐位有意义（分类页用不着"换一批"）
    ui->pb_refreshRecommend->setEnabled(m_category.isEmpty());
}

void VideoMenu::startHoverPreview(const QModelIndex &index)
{
    if (!index.isValid())
        return;

    // index 自带模型：首页和收藏页共用这一套预览逻辑，不能写死 m_homeModel
    auto *model = const_cast<QStandardItemModel *>(
                qobject_cast<const QStandardItemModel *>(index.model()));
    if (model == nullptr)
        return;
    if (index.row() == m_hoverRow && model == m_hoverModel)
        return;

    const QString url = index.data(VideoCardDelegate::RoleHlsUrl).toString();
    const bool live = index.data(VideoCardDelegate::RoleLive).toBool();

    // 直播流也走 HLS，但一直有新分片，预览意义不大，先不接
    if (url.isEmpty() || live)
    {
        stopHoverPreview();
        return;
    }

    stopHoverPreview();

    const int row = index.row();
    auto *player = new PreviewPlayer(this);
    m_previews.insert(row, player);
    m_hoverRow = row;
    m_hoverModel = model;

    if (QStandardItem *item = model->item(row))
        item->setData(true, VideoCardDelegate::RolePlaying);

    // 每个 card 各连各的信号：即使同时 hover 多张，画面也只回填到自己的行
    connect(player, &PreviewPlayer::frameReady, this,
            [this, row, model](const QImage &frame) {
        QStandardItem *item = model->item(row);
        if (item == nullptr)
            return;
        item->setData(QPixmap::fromImage(frame), VideoCardDelegate::RolePreview);
        item->setData(true, VideoCardDelegate::RolePlaying);
    });

    // 线程生命周期统一由这里管：预览先自己结束（开流失败/超时/被取消）时，
    // 必须先从 m_previews 摘掉，再 deleteLater；否则表里留下悬空指针，
    // 下一次 stopHoverPreview 调 disconnect(player,...) 会在
    // QObject::disconnect 里访问已释放对象（Qt5Cored 0xc0000005 崩溃的根因）。
    connect(player, &QThread::finished, this, [this, player, row, model]() {
        if (m_previews.value(row) == player)
            m_previews.remove(row);
        if (m_hoverRow == row && m_hoverModel == model)
        {
            m_hoverRow = -1;
            m_hoverModel = nullptr;
        }
        player->deleteLater();
    });

    Q_UNUSED(live)
    player->startPreview(url);
}

void VideoMenu::stopHoverPreview()
{
    if (m_hoverRow >= 0 && m_hoverModel != nullptr)
    {
        if (QStandardItem *item = m_hoverModel->item(m_hoverRow))
        {
            // 关掉播放标记，delegate 下一帧就退回缩略图
            item->setData(false, VideoCardDelegate::RolePlaying);
            item->setData(QVariant(), VideoCardDelegate::RolePreview);
        }
    }
    m_hoverRow = -1;
    m_hoverModel = nullptr;

    const QList<PreviewPlayer *> players = m_previews.values();
    m_previews.clear();
    for (PreviewPlayer *player : players)
    {
        if (player == nullptr)
            continue;
        // 只断 frameReady；不能断这个对象的全部信号——startHoverPreview 里挂在
        // finished 上的“摘表 + deleteLater”也要保留，否则线程退出后对象没人回收。
        disconnect(player, &PreviewPlayer::frameReady, this, nullptr);
        player->stopPreview();
    }
}

void VideoMenu::clearPreviews()
{
    stopHoverPreview();
}


void VideoMenu::debugPlayFirstTvChannel()
{
    showPage(2);    // 电视频道页
    QTimer::singleShot(1500, this, [this]() {
        if (ui->lw_tvChannel->count() == 0)
        {
            return;
        }
        QListWidgetItem *item = ui->lw_tvChannel->item(0);
        emit ui->lw_tvChannel->itemClicked(item);   // 走和真实点击一样的槽
    });
}

void VideoMenu::showFailedTasks()
{
    if (m_failDialog == nullptr)
    {
        m_failDialog = new QDialog(this);
        m_failDialog->setWindowTitle(QStringLiteral("转码失败任务"));
        m_failDialog->resize(600, 380);

        auto *layout = new QVBoxLayout(m_failDialog);

        auto *hint = new QLabel(QStringLiteral(
                                    "源文件损坏、编码不支持或转码超时都会落到这里。"
                                    "可重试（源文件还在时）或直接删除。"), m_failDialog);
        hint->setWordWrap(true);
        hint->setStyleSheet(QStringLiteral("color:#8a8f99;"));
        layout->addWidget(hint);

        m_failList = new QListWidget(m_failDialog);
        layout->addWidget(m_failList, 1);

        auto *row = new QHBoxLayout;
        auto *refreshBtn = new QPushButton(QStringLiteral("刷新"), m_failDialog);
        auto *retryBtn = new QPushButton(QStringLiteral("重试转码"), m_failDialog);
        auto *deleteBtn = new QPushButton(QStringLiteral("删除"), m_failDialog);
        auto *closeBtn = new QPushButton(QStringLiteral("关闭"), m_failDialog);
        row->addWidget(refreshBtn);
        row->addStretch(1);
        row->addWidget(retryBtn);
        row->addWidget(deleteBtn);
        row->addWidget(closeBtn);
        layout->addLayout(row);

        connect(closeBtn, &QPushButton::clicked, m_failDialog, &QDialog::close);
        connect(refreshBtn, &QPushButton::clicked, this, [this]() {
            m_expectingFailures = true;
            NetClient::instance()->fetchFailedTasks();
        });
        connect(retryBtn, &QPushButton::clicked, this, [this]() {
            QListWidgetItem *item = m_failList->currentItem();
            if (item == nullptr)
                return;
            NetClient::instance()->retryVideo(item->data(Qt::UserRole).toLongLong());
        });
        connect(deleteBtn, &QPushButton::clicked, this, [this]() {
            QListWidgetItem *item = m_failList->currentItem();
            if (item == nullptr)
                return;
            if (QMessageBox::question(m_failDialog, QStringLiteral("删除失败任务"),
                                      QStringLiteral("确定删除「%1」吗？").arg(item->text()))
                    != QMessageBox::Yes)
                return;
            NetClient::instance()->deleteVideo(item->data(Qt::UserRole).toLongLong());
        });
    }

    m_failDialog->show();
    m_failDialog->raise();
    m_failDialog->activateWindow();

    m_expectingFailures = true;
    NetClient::instance()->fetchFailedTasks();
}

void VideoMenu::fillFailedTasks(const vp::VideoList &items)
{
    if (m_failList != nullptr)
    {
        m_failList->clear();
        for (const vp::VideoItem &item : items)
        {
            auto *row = new QListWidgetItem(
                        QStringLiteral("%1   ·   %2   ·   %3")
                        .arg(item.title, item.category, item.createdAt), m_failList);
            row->setData(Qt::UserRole, item.id);
        }
        if (items.isEmpty())
            m_failList->addItem(QStringLiteral("没有失败任务 🎉"));
    }

    if (m_failButton != nullptr)
        m_failButton->setText(QStringLiteral("转码失败任务 (%1)").arg(items.size()));
}


void VideoMenu::onLibraryContextMenu(const QPoint &pos)
{
    if (m_library == nullptr)
        return;

    QTableWidgetItem *cell = ui->tw_library->itemAt(pos);
    if (cell == nullptr)
        return;

    const int row = cell->row();
    QTableWidgetItem *nameItem = ui->tw_library->item(row, 0);
    if (nameItem == nullptr)
        return;

    const QString path = nameItem->data(Qt::UserRole).toString();
    if (path.isEmpty())
        return;
    const QString title = nameItem->text();

    QMenu menu(this);
    QAction *playAction = menu.addAction(QStringLiteral("播放"));
    QAction *revealAction = menu.addAction(QStringLiteral("打开所在文件夹"));
    menu.addSeparator();
    QAction *removeAction = menu.addAction(QStringLiteral("从媒体库移除（不删文件）"));
    menu.addSeparator();
    QAction *deleteAction = menu.addAction(QStringLiteral("删除本地文件…"));

    QAction *chosen = menu.exec(ui->tw_library->viewport()->mapToGlobal(pos));
    if (chosen == nullptr)
        return;

    if (chosen == playAction)
    {
        auto *dialog = new Dialog(this);
        dialog->setAttribute(Qt::WA_DeleteOnClose);
        dialog->playMedia(path, title, m_library->progressOf(path));
        connect(dialog, &Dialog::SIG_closed, this, [this, path](int seconds) {
            m_library->upsertProgress(path, seconds);
            refreshLibraryTable();
        });
        dialog->show();
        return;
    }

    if (chosen == revealAction)
    {
        QDesktopServices::openUrl(QUrl::fromLocalFile(QFileInfo(path).absolutePath()));
        return;
    }

    if (chosen == removeAction)
    {
        // 只删索引，不碰磁盘文件——用户可能只是不想在这里看到它
        m_library->remove(path);
        refreshLibraryTable();
        ui->tw_library->setFocus();
        return;
    }


    if (chosen == deleteAction)
    {
        const QString question = QStringLiteral("将永久删除磁盘上的文件，不可恢复：\n\n%1\n\n确定继续吗？").arg(path);
        if (QMessageBox::warning(this, QStringLiteral("删除本地文件"), question,
                                 QMessageBox::Yes | QMessageBox::No, QMessageBox::No) != QMessageBox::Yes)
            return;

        if (!QFile::exists(path))
        {
            // 文件已经不在（手动删过/移走了）：只清索引，并如实告知
            m_library->remove(path);
            refreshLibraryTable();
            QMessageBox::information(this, QStringLiteral("文件不存在"),
                                     QStringLiteral("磁盘上已经找不到这个文件，已只从媒体库移除。"));
            return;
        }
        if (!QFile::remove(path))
        {
            QMessageBox::warning(this, QStringLiteral("删除失败"),
                                 QStringLiteral("文件被占用或没有权限，删除失败。"));
            return;
        }

        m_library->remove(path);
        refreshLibraryTable();
    }
}


void VideoMenu::onHistoryContextMenu(const QPoint &pos)
{
    QTableWidgetItem *cell = ui->tw_history->itemAt(pos);
    const int row = (cell != nullptr) ? cell->row() : -1;

    QMenu menu(this);
    QAction *playAction = nullptr;
    QAction *deleteAction = nullptr;
    qint64 vid = 0;
    if (row >= 0)
    {
        QTableWidgetItem *titleItem = ui->tw_history->item(row, 0);
        vid = (titleItem != nullptr) ? titleItem->data(Qt::UserRole).toLongLong() : 0;
        playAction = menu.addAction(QStringLiteral("继续播放"));
        deleteAction = menu.addAction(QStringLiteral("删除这条记录"));
        menu.addSeparator();
    }
    QAction *clearAction = menu.addAction(QStringLiteral("清空观看历史"));

    QAction *chosen = menu.exec(ui->tw_history->viewport()->mapToGlobal(pos));
    if (chosen == nullptr)
        return;

    if (chosen == playAction && vid > 0)
    {
        onHistoryActivated(ui->tw_history->model()->index(row, 0));
        return;
    }
    if (chosen == deleteAction && vid > 0)
    {
        NetClient::instance()->deleteHistory(vid);
        return;
    }
    if (chosen == clearAction)
    {
        if (QMessageBox::question(this, QStringLiteral("清空观看历史"),
                                  QStringLiteral("确定清空全部观看记录吗？此操作不可恢复。"))
                != QMessageBox::Yes)
            return;
        NetClient::instance()->deleteHistory(0);
    }
}


void VideoMenu::syncLiveUrlWithAccount(bool force)
{
    // 推流地址完全由服务端下发（rtmps://host:1936/live/<一次性流名>?token=xxx），
    // 客户端不再拼任何密钥；凭证用掉后由 refreshPushTicket() 换新的。
    const vp::UserInfo user = NetClient::instance()->user();
    const QString issued = user.pushUrl;

    const QString current = ui->le_rtmpUrl->text().trimmed();
    const bool isAuto = current.isEmpty()
            || current.startsWith(QStringLiteral("rtmp://"))
            || current.startsWith(QStringLiteral("rtmps://"));

    if (!issued.isEmpty() && (force || isAuto))
    {
        ui->le_rtmpUrl->setText(issued);
        QSettings settings(QStringLiteral("VideoPro"), QStringLiteral("client"));
        settings.setValue(QStringLiteral("live/pushUrl"), issued);
        settings.setValue(QStringLiteral("live/pushExpireAt"), user.pushExpireAt);
    }
}


// ---------------------------------------------------------------------------
// 直播推送：服务端主动推的事件落到这里
// ---------------------------------------------------------------------------

void VideoMenu::applyLiveSnapshot(const QJsonArray &rooms)
{
    m_liveModel->clear();
    for (const QJsonValue &value : rooms)
    {
        const QJsonObject room = value.toObject();
        auto *item = new QStandardItem;
        item->setEditable(false);
        item->setData(room.value(QStringLiteral("title")).toString(), VideoCardDelegate::RoleTitle);
        item->setData(room.value(QStringLiteral("author")).toString(), VideoCardDelegate::RoleAuthor);
        item->setData(room.value(QStringLiteral("hlsUrl")).toString(), VideoCardDelegate::RoleHlsUrl);
        item->setData(room.value(QStringLiteral("viewers")).toInt(), VideoCardDelegate::RoleViews);
        item->setData(static_cast<qint64>(room.value(QStringLiteral("uid")).toDouble()),
                      VideoCardDelegate::RoleOwnerUid);
        item->setData(true, VideoCardDelegate::RoleLive);
        m_liveModel->appendRow(item);
    }

    relayoutCards(ui->lv_live, m_liveDelegate, 2, 4);
    showListHint(ui->lv_live,
                 QStringLiteral("当前没人直播，点右上角「我要开播」开始"),
                 m_liveModel->rowCount() == 0);
}

void VideoMenu::upsertLiveCard(const QJsonObject &room, bool prepend)
{
    const QString hls = room.value(QStringLiteral("hlsUrl")).toString();
    if (hls.isEmpty())
        return;

    for (int row = 0; row < m_liveModel->rowCount(); ++row)
    {
        QStandardItem *item = m_liveModel->item(row);
        if (item != nullptr && item->data(VideoCardDelegate::RoleHlsUrl).toString() == hls)
        {
            item->setData(room.value(QStringLiteral("title")).toString(), VideoCardDelegate::RoleTitle);
            item->setData(room.value(QStringLiteral("viewers")).toInt(), VideoCardDelegate::RoleViews);
            return;
        }
    }

    auto *item = new QStandardItem;
    item->setEditable(false);
    item->setData(room.value(QStringLiteral("title")).toString(), VideoCardDelegate::RoleTitle);
    item->setData(room.value(QStringLiteral("author")).toString(), VideoCardDelegate::RoleAuthor);
    item->setData(hls, VideoCardDelegate::RoleHlsUrl);
    item->setData(room.value(QStringLiteral("viewers")).toInt(), VideoCardDelegate::RoleViews);
    item->setData(static_cast<qint64>(room.value(QStringLiteral("uid")).toDouble()),
                  VideoCardDelegate::RoleOwnerUid);
    item->setData(true, VideoCardDelegate::RoleLive);

    if (prepend)
        m_liveModel->insertRow(0, item);
    else
        m_liveModel->appendRow(item);

    relayoutCards(ui->lv_live, m_liveDelegate, 2, 4);
    showListHint(ui->lv_live, QString(), false);
}

void VideoMenu::removeLiveCard(const QString &name)
{
    const QString suffix = name + QStringLiteral(".m3u8");
    for (int row = 0; row < m_liveModel->rowCount(); ++row)
    {
        QStandardItem *item = m_liveModel->item(row);
        if (item != nullptr && item->data(VideoCardDelegate::RoleHlsUrl).toString().endsWith(suffix))
        {
            m_liveModel->removeRow(row);
            break;
        }
    }
    showListHint(ui->lv_live,
                 QStringLiteral("当前没人直播，点右上角「我要开播」开始"),
                 m_liveModel->rowCount() == 0);
}
