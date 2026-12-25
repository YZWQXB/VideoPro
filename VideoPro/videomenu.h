#ifndef VIDEOMENU_H
#define VIDEOMENU_H

#include <QDialog>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QList>

#include "net/apicontract.h"

namespace Ui {
class VideoMenu;
}

class QLabel;
class QPushButton;
class QComboBox;
class QEvent;
class QListView;
class QStandardItemModel;
class QModelIndex;
class LiveWindow;
class LivePushClient;
class VideoCardDelegate;
class ThumbnailLoader;
class UploadManager;
class LocalLibrary;
class ScanThread;
class PreviewPlayer;
class QDialog;
class QListWidget;
class QMenu;
class QAction;
class QMouseEvent;
class QDragEnterEvent;
class QDropEvent;

/**
 * @brief 主界面（哔哩哔哩风格）
 *
 * 当前只做「视图层」的事情：左侧/顶部导航切换 QStackedWidget 的页面、
 * 同步按钮选中态、刷新窗口标题。所有业务逻辑（登录态、拉取列表、
 * 打开播放器、上传、推流）一律留空，等接入 TCP / FFmpeg 模块时再补。
 */
class VideoMenu : public QDialog
{
    Q_OBJECT

public:
    explicit VideoMenu(QWidget *parent = nullptr);
    ~VideoMenu();

    /**
     * @brief 以代码方式跳到某一页（0 首页 … 8 设置）
     *
     * 目前用于两处：① 后续「点首页卡片打开详情」等流程需要程序化跳页；
     * ② 设计评审时用 --shot 批量导出各页面截图。
     */
    void showPage(int page);

    /// 外部投递上传任务（命令行调试与"媒体库上传到服务器"复用）
    void enqueueUpload(const QStringList &paths);

    /// 退出登录后重新登录成功：刷新账号态、回到首页并重载（由 main 的登录流程调用）
    void resumeAfterLogin();

    /// 调试：对首页指定行触发悬停预览（模拟鼠标扫过卡片）
    void debugHoverRow(int row);

    /// 外部触发目录扫描（命令行调试用）
    void scanFolder(const QString &directory);

    /// 调试用：直接切到某个分类（--category 截图验证用）
    void showCategory(const QString &code);

    /// 调试用：对第一张卡片触发悬停预览（--hover 截图验证用）
    void debugHoverFirst();

    /// 推流地址跟随当前登录账号：只有"自动生成"的地址才重写，用户手改过的保留
    /// force=true 时无条件按当前账号重算（登录后用），否则只修正"自动生成"的地址
    void syncLiveUrlWithAccount(bool force = false);

    /// 转码失败任务面板（上传管理页入口 + --failures 调试入口）
    void showFailedTasks();

    /// 调试用：进电视页并触发第一个频道的点击（--tv-play 复现崩溃）
    void debugPlayFirstTvChannel();

signals:
    /// 退出登录清理完成：主窗口应关闭并回到登录页（由 main 的启动流程负责）
    void SIG_logoutRequested();

private slots:
    void onNavHome();
    void onNavLive();
    void onNavTV();
    void onNavFav();
    void onNavHistory();
    void onNavLibrary();
    void onNavUpload();
    void onNavSettings();

    /// 「开始直播」/「直播工作室」：打开内嵌的直播模块（原 recordvideo）
    void onStartLiveStudio();
    /// 真正创建并显示直播工作室（拿到新凭证后调用）
    void openLiveStudio(const QString &pushUrl);
    /// 重新登录：清掉本地会话后弹登录框
    void onRelogin();
    /// 退出登录：吊销 token → 清会话与个人缓存 → 跳登录页
    void logout();

    /// 搜索框回车 / 点「搜索」
    void onSearch();
    /// 列表回包
    void onVideoListReceived(int page, int total, const vp::VideoList &items);
    void onVideoListFailed(int code, const QString &message);
    /// 首页推荐回包（每次 6 条）
    void onRecommendReceived(const vp::VideoList &items);
    /// 分类按钮点击（推荐 / 六大分类）
    void onCategoryClicked();
    /// 刷新推荐：换一批
    void onRefreshRecommend();
    /// 双击卡片开播放器
    void onCardActivated(const QModelIndex &index);
    void onSocialList(int kind, const vp::VideoList &items);
    void onLiveList(const vp::VideoList &items);
    /// 推送事件：整表替换 / 插入或更新一张卡 / 移除一张卡
    void applyLiveSnapshot(const QJsonArray &rooms);
    void upsertLiveCard(const QJsonObject &room, bool prepend);
    void removeLiveCard(const QString &name);
    void onFavContextMenu(const QPoint &pos);
    void onHomeContextMenu(const QPoint &pos);
    void onHistoryActivated(const QModelIndex &index);
    /// 本地媒体库右键：播放 / 打开所在文件夹 / 从媒体库移除 / 删除本地文件
    void onLibraryContextMenu(const QPoint &pos);
    /// 观看历史右键：继续播放 / 删除这条 / 清空
    void onHistoryContextMenu(const QPoint &pos);

private:
    void applyNav(int page, const QString &title);
    void connectNav();
    void refreshStyle();
    void setupGrid();
    void fitCover(QLabel *cover);
    void loadSettings();
    void saveSettings();
    void refreshAccountState();

    void setupCardViews();
    void relayoutCards(const QListView *view, VideoCardDelegate *delegate,
                       int minColumns, int maxColumns, bool fitHeight = true);
    void appendVideos(QStandardItemModel *model, const vp::VideoList &items, bool replace);
    void loadHomeFeed(const QString &keyword = QString());
    void loadTvChannels();

    /// 分类切换：code 为空表示「推荐」
    void loadCategory(const QString &code);
    /// 请求首页推荐；refresh=false 时首次进入也要带上"当前批"做排除
    void loadRecommend();
    /// 分类按钮选中态同步
    void updateCategoryButtons();

    /// 右键「编辑信息」：弹窗改标题/分类/简介/状态
    void editVideoAt(const QModelIndex &index);

    void fillFailedTasks(const vp::VideoList &items);

    /// 悬停预览：开始/结束
    void startHoverPreview(const QModelIndex &index);
    void stopHoverPreview();
    /// 清理所有预览播放器（换列表时调用，避免旧卡片继续解码）
    void clearPreviews();

    /// 上传页的分类下拉（代码创建，避免动 .ui 的布局）
    void setupUploadCategory();
    /// 当前选中的上传分类 code；未选返回空
    QString selectedUploadCategory() const;

    void addUploadFiles(const QStringList &paths);
    void refreshLibraryTable();
    void addLocalFiles(const QStringList &paths);
    void scanLibraryDirectory(const QString &dir);
    void refreshUploadRow(int index);
    void syncUploadButtons();
    /// 点右上角头像：弹出账号菜单（标题 + 退出登录）
    void showAvatarMenu();
    void showListHint(QListView *view, const QString &text, bool visible);

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;
    void dragEnterEvent(QDragEnterEvent *event) override;
    void dropEvent(QDropEvent *event) override;

private:
    Ui::VideoMenu *ui;
    QList<QLabel *> m_covers;          // 直播页封面（其余页面已改用 delegate）
    LiveWindow *m_liveWindow;
    QTimer     *m_liveTimer = nullptr;   ///< 直播广场兜底刷新（WS 断线时才会用到）
    LivePushClient *m_livePush = nullptr; ///< 直播状态推送（WebSocket）
    bool m_pendingLiveStudio = false;      ///< 已请求新凭证，等回调开工作室

    QMenu  *m_avatarMenu = nullptr;        ///< 头像操作菜单（代码创建）
    QAction *m_avatarTitle = nullptr;      ///< 菜单顶部：当前账号/未登录（不可点）
    QAction *m_logoutAction = nullptr;     ///< "退出登录"

    QStandardItemModel  *m_homeModel;
    QStandardItemModel  *m_favModel;
    QStandardItemModel  *m_liveModel;
    VideoCardDelegate   *m_homeDelegate;
    VideoCardDelegate   *m_favDelegate;
    VideoCardDelegate   *m_liveDelegate;
    ThumbnailLoader     *m_thumbs;
    QLabel              *m_homeHint;
    QLabel              *m_favHint;
    QLabel              *m_liveHint;
    int                  m_homePage;
    int                  m_homeTotal;
    UploadManager       *m_uploads;
    LocalLibrary        *m_library;
    ScanThread          *m_scanner;
    int                  m_scanAdded;
    QString              m_keyword;    // 当前搜索词，空表示未搜索
    bool                 m_expectingTv; // 下一次列表回包是给电视频道页的

    // ---- 分类与推荐 ----
    QString              m_category;    // 空 = 推荐；否则为 animation/…/entertainment
    QList<qint64>        m_lastRecommend;   // 上一批推荐 id，刷新时排除
    QComboBox           *m_uploadCategory;  // 上传页分类选择
    QPushButton         *m_failButton;      // 上传页「转码失败任务」入口
    QDialog             *m_failDialog;      // 失败任务面板
    QListWidget         *m_failList;
    bool                 m_expectingFailures;

    // ---- 悬停预览 ----
    QHash<int, PreviewPlayer *> m_previews; // 行号 → 独立播放器（每张卡片互不影响）
    int                  m_hoverRow;        // 当前悬停行，-1 表示没有
    QStandardItemModel  *m_hoverModel = nullptr; // 当前悬停行所属的模型（首页/收藏共用预览）
};

#endif // VIDEOMENU_H
