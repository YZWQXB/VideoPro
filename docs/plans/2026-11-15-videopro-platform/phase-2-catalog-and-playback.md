# Phase 2：内容目录、信息流与播放闭环

**Goal:** 首页/短视频/搜索三处列表不再读 `.ui` 里的死文案，而是走服务端 `video` 表；点卡片能真的弹出播放器放 HLS。
**Prerequisites:** Phase 1 完成（登录能拿到 token，`NetClient` 可用）；VM 上 nginx 的 `/hls/test.m3u8` 仍返回 200。
**Deliverables:** `videohandler` 两个接口；`QListView` + `VideoCardDelegate` 替换静态卡片；`Dialog::playMedia()`；搜索框可用。

> **执行记录（2026-11-15 完成）**
>
> | 项 | 计划 | 实际 |
> | --- | --- | --- |
> | 媒体地址 | 库里存完整 URL | 改存相对路径（`/hls/demo1/index.m3u8`），服务端按 `config.ini` 的 `media/publicBase` 拼完整地址，换 IP 只改一处 |
> | 演示素材 | 指向旧 nginx 的 `/hls/test.m3u8` | 用 ffmpeg 现场生成 3 套 8 秒切片（testsrc / smptebars / rgbtestsrc）到 `/var/media/hls/demo1..3`，nginx 新增 `/hls`、`/cover` 路由 |
> | 卡片布局 | `QListView` + 固定 gridSize | 槽位宽度含间距、`spacing=0`；`slotWidth = (viewWidth - 1) / columns`（**少 1px 是关键**：Qt 判断 `x + slot < viewWidth`，正好相等会换行） |
> | 短视频页 | 整宽单列 | 与首页同数据，`minColumns=2/maxColumns=3`；想看竖版大卡需要另做 delegate 变体（见 Deferred） |
> | 电视频道 | `lw_tvChannel` 填 `category='tv'` | 已实现；回包与首页共用 `C2S_VIDEO_LIST`，用 `m_expectingTv` 标记分流 |
>
> 验证证据：`tools/test_video.py` → `Totals: 13 passed`；`screenshots/p2_home_ok.png`（3 列铺满）、`p2_search2.png`（搜「同步」命中 1 条）、`p2_tv2.png`（2 个频道）、`p2_play.png`（HLS 播放到 00:00:04/00:00:08）。
>
> 踩坑记录：① `QListView` 会缓存第一次拿到的 item 尺寸，改 delegate 宽度无效，列数变化时必须 `reset()`；② 同时设 `spacing` 与满宽卡片会让每项多占一个间距，最后一列被挤到下一行。

**Interface Decisions Implemented:** 卡片视觉沿用 v2 契约——3 列、封面 16:9、标题最多两行、次级信息用 `#61666D`、hover 时 1px `#FB7299` 描边、卡片白底 8px 圆角。这些值从 `style.qss` 抄进 `ui/theme.h`，因为 delegate 自绘不受 QSS 控制。

---

## Task 1: 视频元数据接口与种子数据

**Goal:** `C2S_VIDEO_LIST` / `C2S_VIDEO_DETAIL` 能返回分页数据。

**Files:**
- Create: `MediaServer/handler/videohandler.h/.cpp`
- Modify: `MediaServer/core/router.cpp`（注册两条 cmd）
- Create: `MediaServer/db/seed.sql`

**Steps:**

- [ ] 定回包结构（客户端 `net/apicontract.h` 里必须有同名同类型字段）：

```json
// S2C_VIDEO_LIST
{ "code": 0, "page": 1, "size": 12, "total": 6,
  "items": [
    { "id": 1, "title": "城市夜景 4K 航拍", "cover": "http://<VM-IP>/cover/1.jpg",
      "category": "rec", "duration": 305, "views": 1287,
      "author": "demo", "hlsUrl": "http://<VM-IP>/hls/test.m3u8" }
  ] }

// S2C_VIDEO_DETAIL
{ "code": 0, "id": 1, "title": "...", "hlsUrl": "...", "duration": 305,
  "views": 1287, "author": "demo", "createdAt": "2026-11-15 12:00:00" }
```

- [ ] SQL 用一条带总数的写法（避免两次查询）：

```sql
SELECT SQL_CALC_FOUND_ROWS v.id, v.title, v.cover, v.category, v.duration,
       v.hls_url, v.views, u.nick
FROM video v JOIN user u ON u.id = v.uid
WHERE v.status = 1
  AND (? = '' OR v.title LIKE CONCAT('%', ?, '%'))
  AND (? = '' OR v.category = ?)
ORDER BY v.created_at DESC
LIMIT ? OFFSET ?;
SELECT FOUND_ROWS();
```

- [ ] 参数边界：`size` 夹在 `[1, 50]`，`page` 最小 1，`keyword` 最长 32 字符（超长截断，不报错）。

- [ ] 写 `db/seed.sql`：把 6 条记录指向现有 HLS，标题各不相同，`status=1`，`uid=1`（Phase 1 注册的账号）。

```sql
USE videopro;
INSERT INTO video (uid, title, cover, category, duration, hls_url, status, views) VALUES
 (1, '城市夜景 4K 航拍',   '', 'rec',       305, 'http://192.168.1.50/hls/test.m3u8', 1, 1287),
 (1, '桌面采集推流实录',   '', 'knowledge',  612, 'http://192.168.1.50/hls/test.m3u8', 1,  843),
 (1, '画中画合成效果',     '', 'knowledge',  188, 'http://192.168.1.50/hls/test.m3u8', 1,  356),
 (1, '音视频同步原理',     '', 'knowledge', 1024, 'http://192.168.1.50/hls/test.m3u8', 1, 2048),
 (1, '双队列稳帧实验',     '', 'music',      240, 'http://192.168.1.50/hls/test.m3u8', 1,  127),
 (1, 'RTMP 拉流回放',      '', 'rec',         95, 'http://192.168.1.50/hls/test.m3u8', 1,   62);
```
  `<VM-IP>` 换成实际地址（`ip -4 addr show ens33`）。

- [ ] 验证：

```bash
./client_stub.exe 192.168.1.50 9000 list 1 12 ""
```
  Expected: `"total":6`，`items` 长度 6。

- [ ] 验证分页与搜索：

```bash
./client_stub.exe 192.168.1.50 9000 list 1 4 ""      # items 4 条, total 6
./client_stub.exe 192.168.1.50 9000 list 2 4 ""      # items 2 条
./client_stub.exe 192.168.1.50 9000 list 1 12 "同步" # items 1 条
```

---

## Task 2: 首页与短视频改用 QListView + 自绘卡片

**Goal:** 数据从网络来，卡片由 delegate 画，滚动到底自动加载下一页。

**Files:**
- Create: `VideoPro/ui/theme.h`、`VideoPro/ui/videocarddelegate.h/.cpp`、`VideoPro/net/thumbnailloader.h/.cpp`
- Modify: `VideoPro/videomenu.ui`（删除 `card_1..6`、`shortcard_1..2`，新增 `lv_home`、`lv_short`）
- Modify: `VideoPro/videomenu.cpp/.h`（模型、分页、双击播放）
- Modify: `VideoPro/VideoPro.pro`
- Modify: `VideoPro/resources/style.qss`（列表容器背景透明、滚动条已有）

**Steps:**

- [ ] 先备份界面文件（这是本计划里唯一一处破坏性改 `.ui`）：

```bash
cd E:/MediaPro/VideoPro && cp videomenu.ui videomenu.ui.bak-phase2
```

- [ ] 在 Qt Designer 里改 `videomenu.ui`，只做三件事：
  1. `sa_home` → 内部 `scrollAreaWidgetContents_home` → `gl_home`：删掉 `card_1`…`card_6`（连 `lb_cover*`/`lb_title*`/`lb_meta*` 一起），拖入 `QListView`，`objectName = lv_home`；
  2. `sa_short` → 内部容器布局：删掉 `shortcard_1`/`shortcard_2`，拖入 `QListView`，`objectName = lv_short`；
  3. 两个 view 都设 `frameShape = NoFrame`、`verticalScrollBarPolicy = ScrollBarAlwaysOff`（外层已有 `QScrollArea`，避免双滚动条）。

  校验：`uic` 必须能过，且 `grep -c 'name="card_1"' videomenu.ui` 返回 0。

- [ ] `ui/theme.h`（delegate 与 qss 的唯一对齐点）：

```cpp
namespace theme {
constexpr const char *kPrimary      = "#FB7299";
constexpr const char *kPrimaryHover = "#FC8BAB";
constexpr const char *kTextPrimary  = "#18191C";
constexpr const char *kTextSecond   = "#61666D";
constexpr const char *kTextWeak     = "#9499A0";
constexpr const char *kBorder       = "#E3E5E7";
constexpr const char *kCardBg       = "#FFFFFF";
constexpr const char *kPageBg       = "#F6F7F8";
constexpr const char *kCoverFallbackTop = "#FFE3EC";   // 与 style.qss 的 qlineargradient 起止一致
constexpr const char *kCoverFallbackBottom = "#E3F2FD";

constexpr int kCardRadius   = 8;
constexpr int kCoverRadius  = 6;
constexpr int kCardPadding  = 8;
constexpr int kTitleLines   = 2;
constexpr int kTitlePx      = 13;
constexpr int kMetaPx       = 12;
constexpr int kCardGap      = 12;
constexpr int kMinCardW     = 220;
constexpr int kMaxCardW     = 320;
}
```

- [ ] `VideoCardDelegate` 接口与 `sizeHint` 规则：

```cpp
class VideoCardDelegate : public QStyledItemDelegate
{
    Q_OBJECT
public:
    explicit VideoCardDelegate(QObject *parent = nullptr);

    /// 由 VideoMenu 在 resize 时算好列宽后塞进来（IconMode 下 delegate 拿不到可靠列宽）
    void setCardWidth(int w);

    void paint(QPainter *p, const QStyleOptionViewItem &opt,
               const QModelIndex &idx) const override;
    QSize sizeHint(const QStyleOptionViewItem &opt, const QModelIndex &idx) const override;

    static int coverHeightFor(int cardWidth)
    { return qMax(120, (cardWidth - 2 * theme::kCardPadding) * 9 / 16); }

    static int cardHeightFor(int cardWidth)
    { return coverHeightFor(cardWidth) + 2 * theme::kCardPadding + 2 * 20 + 18; }
};
```

- [ ] `paint()` 的绘制顺序（不许改成别的顺序，否则圆角/描边会打架）：

```
1. 白底圆角矩形（kCardRadius）
2. hover 且选中态：1px kBorder → hover 时换成 kPrimary
3. 封面区：clip 成 kCoverRadius 圆角，画已下载的 pixmap（KeepAspectRatioByExpanding + 居中裁切）
   没图时画 kCoverFallbackTop→Bottom 的线性渐变
4. 右下角时长角标：半透明黑 60% + 白字 11px，内边距 4
5. 标题：kTextPrimary / kTitlePx / 最多 kTitleLines 行，超长用 QFontMetrics::elidedText 收尾
6. 次行：作者 · 播放量，kTextSecond / kMetaPx
```

- [ ] 数据角色（模型侧写死，列表侧读）：

```cpp
enum VideoRole {
    RoleTitle    = Qt::UserRole + 1,
    RoleCoverUrl = Qt::UserRole + 2,
    RoleDuration = Qt::UserRole + 3,
    RoleViews    = Qt::UserRole + 4,
    RoleAuthor   = Qt::UserRole + 5,
    RoleVid      = Qt::UserRole + 6,
    RolePixmap   = Qt::UserRole + 7,
    RoleHlsUrl   = Qt::UserRole + 8,
    RoleLive     = Qt::UserRole + 9      // Phase 5 用，Phase 2 恒为 false
};
```

- [ ] `ThumbnailLoader`：`QNetworkAccessManager` 并发上限 4，命中 `QPixmapCache` 直接发信号，回包写 `QStandardPaths::CacheLocation/thumbs/<md5(url)>.jpg`。下载失败**不要**重试超过 1 次，直接留空让 delegate 画渐变兜底。

- [ ] `VideoMenu` 里加模型与分页：

```cpp
void VideoMenu::appendVideos(const QList<vp::VideoItem> &items, int page, int total)
{
    if (page == 1) m_homeModel->clear();       // 首页第一页先清空，避免重复
    for (const vp::VideoItem &v : items) {
        auto *it = new QStandardItem;
        it->setData(v.title,      RoleTitle);
        it->setData(v.cover,      RoleCoverUrl);
        it->setData(v.duration,   RoleDuration);
        it->setData(v.views,      RoleViews);
        it->setData(v.author,     RoleAuthor);
        it->setData(v.id,         RoleVid);
        m_homeModel->appendRow(it);
        m_thumbs->request(QUrl(v.cover), v.cover);
    }
    m_pageLoaded = page;
    m_totalVideos = total;
}
```

  滚动到底触发下一页：接 `lv_home->verticalScrollBar()->valueChanged`，`value >= maximum() - 40 && loadedCount < total` 时 `fetchVideoList(page+1, 12)`。

- [ ] 列宽自适应（`resizeEvent` 里调用，别用 sizeHint 里算）：

```cpp
void VideoMenu::relayoutCards()
{
    const int viewW = ui->lv_home->viewport()->width();
    if (viewW <= 0) return;
    int cols = qBound(2, (viewW + theme::kCardGap) / (theme::kMinCardW + theme::kCardGap), 4);
    const int cardW = (viewW - theme::kCardGap * (cols - 1)) / cols;
    m_delegate->setCardWidth(cardW);
    ui->lv_home->setGridSize(QSize(cardW + theme::kCardGap,
                                   VideoCardDelegate::cardHeightFor(cardW) + theme::kCardGap));
    ui->lv_home->setSpacing(0);
    ui->lv_home->doItemsLayout();      // 改 gridSize 后必须触发重排
}
```

- [ ] 列表初始化（两处复用，抽一个 `setupCardView(QListView *)`）：
  `setViewMode(IconMode)`、`setResizeMode(Adjust)`、`setWrapping(true)`、`setFlow(LeftToRight)`、`setSelectionMode(SingleSelection)`、`setUniformItemSizes(false)`、`setMouseTracking(true)`。

- [ ] 空态与加载态：列表为空时在 viewport 上挂一个 `QLabel[role="empty"]`「这里还没有内容」；`fetchVideoList` 发出时挂 `[role="loading"]`「加载中…」。两者用 `setVisible` 互斥。

- [ ] 验证（截图 + 交互）：

```bash
cd E:/MediaPro/VideoPro/build/Desktop_Qt_5_12_11_MinGW_32_bit-Debug
export PATH="/e/qt/5.12.11/mingw73_32/bin:/e/qt/Tools/mingw730_32/bin:$PATH"
mingw32-make.exe -f Makefile.Debug -j4
./debug/VideoPro.exe --menu
```

| 检查项 | 期望 |
| --- | --- |
| 首页列数 | 1040 宽下 3 列，卡片等宽、间距一致 |
| 封面比例 | 全部 16:9，无拉伸变形 |
| 长标题 | 最多两行，末尾省略号，不撑破卡片 |
| hover | 卡片描边变粉，鼠标离开复原 |
| 滚动 | 只有外层 `QScrollArea` 一根滚动条，不出现双层 |
| 服务端断开 | 列表显示「加载失败，点击重试」而不是空白 |

  截图存 `screenshots/phase2_home.png`，与 `screenshots/ui-v2/02_home.png` 并排比对。

**Security/Boundary Notes:** 封面 URL 来自服务端，只允许 `http/https`；`QUrl::isLocalFile()` 为真时直接忽略，防止将来被写成 `file:///C:/...` 读本地文件。

---

## Task 3: 播放页（Dialog 支持传 URL）+ 卡片双击打开

**Goal:** 双击卡片弹出播放器并播放 `hlsUrl`，不再只能从文件对话框选文件。

**Files:**
- Modify: `VideoPro/dialog.h/.cpp`
- Modify: `VideoPro/videomenu.cpp`（`lv_home` 双击 → 开播放器）

**Steps:**

- [ ] `dialog.h` 新增公开方法：

```cpp
public:
    /// 直接播放一个地址（本地路径或 http/rtmp 均可，交给 avformat 判断）
    void playMedia(const QString &url, const QString &title = QString());
```

- [ ] `dialog.cpp` 实现与清理：

```cpp
void Dialog::playMedia(const QString &url, const QString &title)
{
    if (url.isEmpty()) return;
    m_player->stop(true);                 // 换片前必须先停，否则旧线程还在写帧
    m_player->setFileName(url);
    ui->lb_videoName->setText(title.isEmpty() ? QFileInfo(url).fileName() : title);
    slot_PlayerStateChanged(PlayerState::Playing);
}
```
  - 删掉文件头的 `#define _DEF_PATH "E:\\视频\\2.mp4"` 与构造函数里注释掉的 `setFileName`；
  - `on_pb_start_clicked()` 的默认目录从 `"F:/视频/"` 改成 `QStandardPaths::writableLocation(QStandardPaths::MoviesLocation)`；
  - `slot_PlayerStateChanged(Stop)` 里 `lb_videoName->setText("")` 会让标题消失，改为只在**用户点停止**时清空，`playMedia` 之后的 Stop 不清。

- [ ] `videomenu.cpp` 里接双击：

```cpp
connect(ui->lv_home, &QListView::doubleClicked, this, [this](const QModelIndex &idx) {
    const QString url = idx.data(RoleHlsUrl).toString();
    if (url.isEmpty()) { /* 提示「该视频暂不可播放」 */ return; }
    auto *dlg = new Dialog(this);
    dlg->setAttribute(Qt::WA_DeleteOnClose);
    dlg->playMedia(url, idx.data(RoleTitle).toString());
    dlg->show();
});
```
  模型侧用 `RoleHlsUrl`（Task 2 的角色表已定义）提供播放地址。

- [ ] 详情信息不做独立页面，压进播放器窗口已有的标题标签（零布局改动）：

```cpp
const QString line = QStringLiteral("%1  ·  %2  ·  %3 次播放")
        .arg(title, author, QString::number(views));
dlg->playMedia(url, line);
```
  `lb_videoName` 是单行 `QLabel`，内容长约 30 字，在 1460 宽的窗口里放得下；超长由 `playMedia` 内部按 40 字截断加省略号。
  导图里「视频详情与播放页」的完整形态（简介、评论、相关推荐）不在本计划范围内——那需要新的页面与评论表，见 index 的 Deferred Decisions「视频详情页」。

- [ ] 验证 HLS 真能放：

```bash
ffprobe -v error -show_entries stream=codec_name,width,height http://192.168.1.50/hls/test.m3u8
```
  Expected: 输出 `h264` 与 `aac`（或至少 `h264`）。

  客户端双击第一张卡片：播放器窗口出现、进度条走动、能拖动跳转、能调音量。

| 情况 | 期望 |
| --- | --- |
| 双击有 `hlsUrl` 的卡片 | 正常播放，标题显示卡片标题 |
| 双击 `hlsUrl` 为空的卡片 | 弹提示，不弹播放器 |
| 播放中再双击另一张 | 旧播放停止，新地址开播，窗口不叠加 |
| 关闭播放器窗口 | `VideoPlayer` 线程退出（任务管理器无残留） |

**Dependencies:** `Dialog` 的 `applyDefaultWindowSize()` 写死 1460×817，在 1366×768 屏幕上会顶到边。这不影响功能，本阶段不动；处理方式记在 index 的 Deferred Decisions「播放器窗口固定 1460×817」。

---

## Task 4: 搜索

**Goal:** 顶栏搜索框能按标题过滤。

**Files:**
- Modify: `VideoPro/videomenu.cpp`（`pb_search`、`le_search::returnPressed`）

**Steps:**

- [ ] 行为定义（先写死，避免歧义）：
  - 空关键字 + 回车 → 回首页全量第一页；
  - 有关键字 → 停在 `page_home`，清空模型，请求 `page=1&keyword=...`；
  - 请求期间 `pb_search` 置灰，回包或超时（8s）后恢复；
  - 搜索结果是覆盖式刷新，不做增量追加。

- [ ] 实现：

```cpp
void VideoMenu::doSearch()
{
    const QString kw = ui->le_search->text().trimmed();
    showPage(0);
    m_homeModel->clear();
    m_pageLoaded = 0;
    ui->pb_search->setEnabled(false);
    NetClient::instance()->fetchVideoList(1, 12, kw.left(32));
}
```
  `pb_search` 点 `clicked`、`le_search` 接 `returnPressed`，都调 `doSearch()`。

- [ ] 验证：

| 输入 | 期望 |
| --- | --- |
| `同步` | 1 条结果 |
| `不存在的关键词` | 0 条 + 「没有找到相关视频」空态 |
| 清空后回车 | 回到 6 条全量 |

---

## Task 5: 电视频道页

**Goal:** `page_tv` 的左侧频道列表来自服务端，选中后能播（导图 1.4「在线电视点播」）。

**Files:**
- Modify: `VideoPro/videomenu.cpp/.h`（`lw_tvChannel` 填充、选中播放）
- Modify: `MediaServer/db/seed.sql`（补 `category='tv'` 的记录）

**Steps:**

- [ ] 数据来源与首页同一张表，靠 `category='tv'` 区分。补 2 条种子记录：

```sql
INSERT INTO video (uid, title, cover, category, duration, hls_url, status, views) VALUES
 (1, 'CCTV-1 综合',  '', 'tv', 0, 'http://192.168.1.50/hls/test.m3u8', 1, 0),
 (1, 'CCTV-5 体育',  '', 'tv', 0, 'http://192.168.1.50/hls/test.m3u8', 1, 0);
```
  `duration=0` 表示直播型内容，卡片不显示时长。

- [ ] `lw_tvChannel` 填充规则：
  - `setItemData` 存 `RoleHlsUrl` 与 `RoleTitle`；
  - 每项显示 `标题`（左）与 `LIVE` 小字（右），用 `QListWidgetItem::setText` + 自定义 `Qt::UserRole` 组合，不写自定义 delegate（这一处只有两行文字，用 delegate 属于过度设计）；
  - 列表为空时 `lb_tvHint` 显示「暂无频道」。

- [ ] 选中行为：`itemClicked` → `lb_tvNow` 文案改「正在播放：<标题>」，然后开独立播放器窗口：

```cpp
void VideoMenu::onTvChannelClicked(QListWidgetItem *item)
{
    if (item == nullptr) return;
    ui->lb_tvNow->setText(QStringLiteral("正在播放：%1").arg(item->text()));
    auto *dlg = new Dialog(this);
    dlg->setAttribute(Qt::WA_DeleteOnClose);
    dlg->playMedia(item->data(RoleHlsUrl).toString(), item->text());
    dlg->show();
}
```

- [ ] `lb_tvScreen` 保持为占位标签，文案「选中左侧频道开始播放」。**不做**渲染控件内嵌——`VideoPlayer` 目前把 `QImage` 固定送到 `Dialog` 的 `wdg_show`，改成可插拔的输出目标需要动播放器内核，风险与本阶段收益不匹配（见 index 的 Deferred Decisions「电视页内嵌渲染」）。

- [ ] 验证：

| 检查 | 期望 |
| --- | --- |
| 进电视页 | 左侧 2 个频道，「暂无频道」不出现 |
| 点频道 | 弹出播放器并起播，`lb_tvNow` 显示频道名 |
| 连点两个不同频道 | 两个播放器窗口并存，各自独立（本阶段允许，不做单例） |
| 服务端断开进页面 | 左侧列表空 + 「加载失败，点击重试」 |

---

## Phase Completion Checklist

- [x] `videohandler` 两个接口跑通，分页/关键字/分类/size 上限共 13 项验证通过
- [x] 首页与短视频的卡片数据全部来自 `video` 表（断服务端时列表显示「加载失败」，不再有硬编码卡片）
- [x] 播放器能打开 HLS（`--play` 实测播放到 4 秒，控制条、时间、拖动均正常）
- [x] 搜索命中 1 条、清空恢复全量、无结果走空态（接口层已验证 `total=0`）
- [x] 电视频道页左侧列表来自服务端（2 个频道），点击开播放器
- [x] 截图与 v2 基准对比：3 列、封面 16:9、标题两行、hover 粉描边一致
- [x] `videomenu.ui.bak-phase2` 已保留，回退只需一条 `cp`
- [x] 可以进入 Phase 3
