# VideoPro 项目分析文档（学习版）

> 适用对象：想通过这个项目学习 Qt、网络编程、FFmpeg、流媒体的读者。
> 标注约定：**【事实】** 表示直接来自代码/配置/实测；**【推断】** 表示基于代码结构做的合理推测（未在代码中显式声明）。
> 代码基线：commit `794d49b`（tag `v1.0`）。所有行号会随改动漂移，定位请以函数名/类名为准。

---

## 目录

1. [项目总体目标与业务流程](#一项目总体目标与业务流程)
2. [整体架构与技术架构](#二整体架构与技术架构)
3. [模块划分与依赖关系](#三模块划分与依赖关系)
4. [核心知识点](#四核心知识点)
5. [目录与文件作用](#五目录与文件作用)
6. [类与函数详解](#六类与函数详解)
7. [关键执行链路](#七关键执行链路)
8. [难点问题、原因分析与解决方案](#八难点问题原因分析与解决方案)
9. [学习重点与阅读顺序](#九学习重点与阅读顺序)
10. [附录](#十附录)

---

## 一、项目总体目标与业务流程

### 1.1 目标

【事实】做一个**自建的视频平台最小闭环**：用户能注册登录、上传自己的视频、别人能浏览/搜索/收藏/观看，并支持作者本人开播推流，其他客户端能拉到直播画面。

【事实】技术上刻意做成**纯自研协议 + 自建转码**，不使用 HTTP REST/Web 框架，全部通信走一个自定义二进制协议的 TCP 长连接，视频分发走 nginx 静态文件（HLS）。

### 1.2 角色与主要业务

| 角色 | 能做的事 | 对应页面 |
| --- | --- | --- |
| 游客 | 浏览推荐、搜索、看直播广场 | 首页（部分功能受限） |
| 登录用户 | 上传、收藏、看历史、看直播、进直播间 | 全部页面 |
| 视频作者 | 编辑标题/分类、下架、删除、重新转码 | 首页卡片右键 |
| 主播 | 采集摄像头/桌面/麦克风，RTMP 推流 | 直播工作室 |

### 1.3 主业务流程（端到端）

```
① 注册/登录
   客户端 sha256(手机号:密码) ──► 服务端 pbkdf2(摘要+盐) 存库 ──► 下发 token(36字节UUID,带过期)

② 上传视频
   选文件 ──► INIT(文件名/大小/分片大小) ──► 逐片 CHUNK(JSON头+二进制) ──► FINISH
                                                              │
   服务端：分片落 /var/media/raw/<uploadId>/ ──► 按序合并为 categories/<分类>/<vid>.mp4
                                                              │
                                                              ▼
                                              转码队列(异步) ──► ffmpeg -f hls ──► hls/<分类>/<vid>/index.m3u8
                                                              └► 抽帧封面 cover/<vid>.jpg

③ 观看视频
   列表接口拿到 hlsUrl ──► 播放器(FFmpeg+SDL2) 拉 m3u8 ──► 逐片解码 ──► 渲染到 QOpenGLWidget
                                     └► 播放开始上报观看次数(5 分钟同人同片去重)
                                     └► 关闭时上报观看进度(写 watch_history.position)

④ 直播
   LiveWindow 采集(摄像头/桌面 + 麦克风) ──► 编码 ──► RTMP 推 rtmp://server:1935/live/<流名>
                                                                  │
                        nginx-rtmp on_publish ──► 127.0.0.1:8081/publish 校验流名末段密钥
                                                                  │ 放行
                                          HLS 切片写 /var/media/livehls/<流名>.m3u8
                                                                  │
                                          直播广场列表(C2S_LIVE_LIST) ──► 其他客户端拉 /live-hls/<流名>.m3u8
```

【推断】业务流程刻意把"上传/转码"做成**异步**（FINISH 立即回包，转码在队列里跑），这样客户端不会因为 ffmpeg 跑几十秒而超时，但代价是列表里会出现 `status=0` 的"转码中"视频（前端需处理）。

---

## 二、整体架构与技术架构

### 2.1 物理拓扑

```
┌─────────────────────┐        自定义协议(TCP 9000)        ┌──────────────────────────┐
│  VideoPro 客户端     │ ◄──────────────────────────────► │  MediaServer (Qt 5.15)    │
│  Qt 5.12 / MinGW32  │                                   │  ├ core: TCP 监听/路由    │
│  ├ UI(8 个页面)      │        静态文件(HTTP 80)           │  ├ handler: 4 组业务      │
│  ├ 播放器(FFmpeg)    │ ◄──────────────────────────────► │  ├ service: 转码队列       │
│  └ 直播(采集/编码)   │        直播(RTMP 1935 / HLS)       │  └ http: 推流鉴权 8081     │
└─────────────────────┘                                   └────────────┬─────────────┘
                                                                        │
                                          ┌─────────────────────────────┼──────────────────────┐
                                          ▼                             ▼                      ▼
                                   MySQL(videopro 库)          /var/media 文件树        nginx(+rtmp 模块)
                                   6 张表                      点播/直播切片/封面        静态分发 + HLS 切片
```

### 2.2 技术栈（全部为事实）

| 层 | 技术 | 版本/位置 | 用途 |
| --- | --- | --- | --- |
| 客户端 UI | Qt Widgets | 5.12.11 MinGW 7.3 32bit | 8 个页面、卡片委托、右键菜单 |
| 客户端渲染 | QOpenGLWidget | `opengl/myopenglwidget.*` | 显示解码后的 `QImage` |
| 客户端解码 | FFmpeg | 4.2.2（工程内 `VideoPro/ffmpeg-4.2.2`） | 解封装/解码/转码（服务端也用它） |
| 客户端音频 | SDL2 | 2.0.10（工程内） | 音频输出、播放线程、互斥量 |
| 客户端采集 | OpenCV + QtMultimedia | `res/opencv`、`live/` | 摄像头/桌面帧、麦克风 PCM |
| 客户端本地库 | SQLite | `locallibrary.cpp` | 本地媒体库索引（播放进度） |
| 服务端框架 | Qt Core (无 GUI) | 5.15.3 | TCP 服务、QProcess 调 ffmpeg |
| 服务端存储 | MySQL 8 + QSql | `db/schema.sql` | 用户/视频/收藏/历史/上传任务 |
| 服务端转码 | ffmpeg CLI | 系统安装 | HLS 切片、封面抽帧 |
| 分发 | nginx + nginx-rtmp-module | `deploy/nginx.conf` | 点播 `/hls/`、直播 `/live-hls/`、推流 1935 |
| 协议 | 自定义二进制 | `shared/protocol/protocol.h` | 4B 长度 + 2B 命令 + JSON/二进制体 |

### 2.3 协议设计要点（很值得学）

| 设计 | 内容 | 为什么这么做 |
| --- | --- | --- |
| 分帧 | `quint32 len + quint16 cmd + body`，其中 **len = 2(cmd) + body.size()**，**不含** len 字段自身那 4 字节 | 【事实】`encodeRawFrame()` 里写 `body.size()+2`；`kHeaderBytes=6`。先读 6 字节头算长度，再读体，天然解决粘包 |
| 上限 | 单帧 2 MiB (`kMaxFrameBytes`) | 容得下 1 MiB 分片 + JSON 头，同时防内存炸弹 |
| 响应码 | `S2C_xxx = C2S_xxx \| 0x8000` | 方向靠最高位区分，不用维护两张表 |
| 两种体 | JSON（业务）/ 原始（分片：JSON头+`\n`+二进制） | 二进制段不能被 JSON 转义破坏，所以单独走 `encodeRawFrame` |
| 增量解包 | `FrameDecoder::feed()` 累积缓冲 | 一次 `readyRead` 可能是半个帧，也可能两三帧粘在一起 |
| 依赖约束 | `protocol.h` 只依赖 QtCore | 【事实】注释明确写了：混进 QWidget 服务端就编不过，保证两端逐字节一致 |

---

## 三、模块划分及依赖关系

### 3.1 客户端模块

```
main.cpp ──┬─► loadlogin(登录框) ──► NetClient(单例)
           └─► VideoMenu(主窗口)
                 ├─► NetClient ──► ThumbnailLoader / UploadManager
                 ├─► QStandardItemModel + VideoCardDelegate（卡片列表 ×5）
                 ├─► Dialog ──► VideoPlayer ──► PacketQueue / MyOpenGLWidget
                 ├─► LocalLibrary(SQLite) + ScanThread
                 └─► LiveWindow ──► PicInPic_Read(采集) / Audio_Read(音频) / SaveVideoFileThread(编码推流)
```

【事实】`NetClient` 是单例（`NetClient::instance()`），承担"连接 + 编解码 + 请求封装 + 应答分发（信号）"四件事，是客户端所有网络行为的中枢。

### 3.2 服务端模块

```
main.cpp ──┬─► Db(单例，MySQL 连接)
           ├─► Server(TcpServer 监听 9000)
           │      └─► ClientSession(每连接) ──► Router::dispatch ──► handler::*
           ├─► AuthHttp(8081，只监听 127.0.0.1) ──► LiveRegistry
           └─► Transcoder(单例队列) ──► QProcess(ffmpeg)
```

### 3.3 依赖方向（谁可以依赖谁）

| 模块 | 允许依赖 | 禁止依赖 | 原因 |
| --- | --- | --- | --- |
| `shared/protocol` | QtCore | QtNetwork/QtWidgets | 两端共用同一份源码 |
| `handler/*` | core、db、service、shared | http（反向） | 分层：HTTP 只做推流鉴权回调 |
| `service/transcoder` | db、shared | handler | 转码只改 `video` 表状态，不参与请求处理 |
| 客户端 `ui/`、`net/` | Qt | `live/`、`videomenu` | 【推断】避免 UI 与网络互引，实际 `videomenu.cpp` 是全项目最大的耦合点 |

---

## 四、核心知识点

| 知识点 | 在项目中的具体落点 | 学它有什么用 |
| --- | --- | --- |
| TCP 粘包/半包处理 | `FrameDecoder::feed()` | 所有自定义协议的必修课 |
| 二进制协议设计 | `protocol.h` 命令表、长度上限、方向位 | 理解为什么不用 JSON-over-HTTP |
| Qt 信号槽与线程亲和性 | `VideoPlayer::run()` 在线程里 `emit SIG_getOneImage`，UI 线程 `slot_setImage` | 跨线程传 `QImage` 靠队列连接 |
| FFmpeg 解封装/解码 | `videoplayer.cpp` 的 `run()`（avformat→avcodec→sws） | 播放器内核就这三步 + 时钟 |
| 音视频同步 | `synchronize_video()` + `audio_clock` | 为什么"音频当主时钟"、为什么 seek 要重置两个时钟 |
| 生产者-消费者 | `PacketQueue` + 读线程/视频线程/音频回调 | 队列水位、阻塞读、退出条件 |
| HLS 原理 | `transcoder.cpp` 的 ffmpeg 参数、`hls/*/index.m3u8` | 为什么 seek 只能到关键帧、为什么切片时长不均 |
| 分片上传与断点续传 | `uploadhandler.cpp` + `uploadmanager.cpp` | 幂等、乱序、续传、校验 |
| MySQL 参数化与事务 | `handler/*` 的 `prepare/bind` | 防注入的基本功 |
| 密码学基础 | `crypto.cpp`（pbkdf2 + 随机盐）、客户端 sha256 摘要 | 为什么不直接存口令 |
| nginx-rtmp 拉流/推流 | `deploy/nginx.conf` 的 rtmp 段 + `on_publish` | 直播链路的最小可用配置 |
| OpenGL 显示 RGB 帧 | `myopenglwidget.cpp` | 比 QLabel 贴图更省 CPU/可缩放 |
| SQLite 本地缓存 | `locallibrary.cpp` | 客户端离线数据设计 |

---

## 五、目录与文件作用

### 5.1 顶层

| 路径 | 作用 | 备注 |
| --- | --- | --- |
| `VideoPro/` | Windows 客户端工程 | 含 FFmpeg/SDL2 第三方库 |
| `MediaServer/` | Linux 服务端工程 | 含 `db/schema.sql`、`deploy/` |
| `shared/protocol/` | 两端共用的协议源码 | 服务端还有一份副本 `MediaServer/shared/`（部署用）【事实】 |
| `res/opencv/` | OpenCV 头/库（80MB，未入库） | 直播采集需要 |
| `tools/` | Python 接口自测脚本 | 直接说协议，不依赖客户端 |
| `tests/` | 独立最小验证程序 | 【事实】每个子目录是一个独立 qmake 工程 |
| `docs/` | 设计/协议/部署/评审文档 | 含 `specs/`、`plans/` |

### 5.2 客户端文件（按职责分组）

| 文件 | 行数 | 作用 | 关键类/函数 |
| --- | --- | --- | --- |
| `main.cpp` | 393 | 入口、命令行调试模式、登录框、主窗口 | `main()`、`parseArgs`【推断】 |
| `videomenu.h/.cpp/.ui` | 207/2052/1998 | **主窗口**：8 个页面 + 网络回调 + 菜单 + 上传队列 | `VideoMenu`（见 6.1） |
| `dialog.h/.cpp/.ui` | 76/343/282 | 播放器窗口：进度、音量、全屏、倍速样式位 | `Dialog` |
| `videoplayer.h/.cpp` | 117/938 | **播放核心**：读线程/视频线程/音频回调 | `VideoPlayer`、`synchronize_video()` |
| `PackQueue.h/.cpp` | 27/99 | 包队列（生产者-消费者） | `packet_queue_put/get/flush` |
| `videoslider.h/.cpp` | 20/20 | 自定义进度条（发 `SIG_valueChanged`） | `VideoSlider` |
| `locallibrary.h/.cpp` | 51/152 | 本地媒体库（SQLite） | `LocalLibrary` |
| `scanthread.h/.cpp` | 35/77 | 目录扫描线程 | `ScanThread` |
| `loadlogin.h/.cpp/.ui` | 46/228/338 | 登录/注册对话框 | `loadlogin` |
| `net/netclient.*` | 143/581 | 协议收发 + 请求封装 + 应答信号 | `NetClient`（单例） |
| `net/uploadmanager.*` | 86/278 | 分片上传状态机 | `UploadManager` |
| `net/thumbnailloader.*` | 40/65 | 封面异步下载 + 缓存 | `ThumbnailLoader` |
| `net/apicontract.h` | 49 | 请求/应答字段名常量 | 避免散落字符串 |
| `ui/videocarddelegate.*` | 57/265 | 卡片绘制（封面/标题/播放量/悬停） | `VideoCardDelegate` |
| `ui/previewplayer.*` | 47/210 | 鼠标悬停静音预览 | `PreviewPlayer` |
| `ui/theme.h` | 44 | 尺寸/颜色常量 | `theme::kMetaPx` 等 |
| `opengl/myopenglwidget.*` | 34/112 | RGB 帧渲染 | `MyOpenGLWidget` |
| `live/livewindow.*` | 94/541 | 直播工作室面板 | `LiveWindow` |
| `live/picinpic_read.*` | 66/265 | 摄像头/桌面采集 + 画中画合成 | `PicInPic_Read` |
| `live/audio_read.*` | 68/251 | 麦克风 PCM 采集 | `Audio_Read` |
| `live/savevideofilethread.*` | 164/823 | **编码 + RTMP 推流 + 本地录像** | `SaveVideoFileThread` |
| `live/camerawindow.*` | 35/43 | 摄像头预览窗口 | `CameraWindow` |
| `live/common.h` | 62 | 直播模块公共包含/宏 | - |

### 5.3 服务端文件

| 文件 | 行数 | 作用 | 关键函数 |
| --- | --- | --- | --- |
| `main.cpp` | 113 | 读配置、连库、起 TCP/HTTP、恢复未完成转码 | - |
| `core/server.*` | 25/47 | TCP 监听，创建 `ClientSession` | `Server::start` |
| `core/clientsession.*` | 47/71 | 单连接上下文（uid/token/socket） | `send()`、`sendRaw()`、`setAuth()` |
| `core/router.*` | 39/160 | **命令分发**：命令号 → handler | `handlerTable()`、`dispatch()`、`requireAuth()`、`reply/replyError` |
| `handler/authhandler.*` | 17/223 | 注册/登录/登出/心跳 | `handleRegister/Login/Logout/Heartbeat` |
| `handler/videohandler.*` | 36/701 | 列表/详情/推荐/编辑/删除/重转/观看/直播列表 | 8 个 `handleXxx` |
| `handler/uploadhandler.*` | 21/379 | 上传三阶段 | `handleInit/Chunk/Finish` |
| `handler/socialhandler.*` | 23/250 | 收藏、观看历史 | 5 个 `handleXxx` |
| `handler/categories.h` | 71 | 分类白名单（防目录穿越） | `categories::isValid()` |
| `service/transcoder.*` | 62/276 | 转码队列（单线程串行） | `enqueue()`、`startNext()`、`onProcessFinished()` |
| `service/crypto.*` | 30/50 | pbkdf2 + 随机盐/hex | `pbkdf2Hex()`、`randomHex()` |
| `http/authhttp.*` | 34/141 | 推流鉴权 HTTP 服务（8081） | `handleSocket()` |
| `service/liveregistry.*` | 38/47 | 直播房间内存表 | `publishStarted/Stopped()`、`snapshot()` |
| `db/db.*` | 37/79 | MySQL 连接单例 | `Db::instance().database()` |
| `db/schema.sql` | - | 建库建表 | 6 张表 |

---

## 六、类与函数详解

> 说明：只列**对外有意义**的函数；纯 getter/一行封装从略。调用关系写"谁调它 / 它调谁"。

### 6.1 客户端：`VideoMenu`（主窗口，2052 行）

【事实】这是全项目最大的类，8 个页面共用一个窗口 + 一个 `QStackedWidget`。

| 函数 | 输入 | 输出/副作用 | 调用关系 | 所在流程 |
| --- | --- | --- | --- | --- |
| `showPage(int)` | 页面序号 0–7 | 切 `st_content`、改标题、触发该页首次加载 | 被侧边栏按钮、`main.cpp --shot` 调；内部调 `applyNav` | 导航 |
| `applyNav(int, QString)` | 页号、标题 | `setCurrentWidget` + 按页拉数据（收藏/历史/设置） | 被 `showPage` 调 | 导航 |
| `connectNav()` | - | 绑定 8 个侧边栏按钮 | 构造时 | 导航 |
| `setupCardViews()` | - | 为 5 个列表创建 model + delegate + `ThumbnailLoader` 连接 | 构造时 | 列表初始化 |
| `relayoutCards(view, delegate, min, max, fitHeight)` | 列表、委托、列数范围 | 按视口宽度算卡片宽，`setGridSize` | 被每个页面数据到达后调 | 响应式布局 |
| `onVideoListReceived(page,total,items)` | 服务端分页结果 | 追加/替换 model，请求封面 | 被 `NetClient::videoListReceived` 触发 | 首页列表 |
| `onRecommendReceived(items)` | 推荐列表 | 填充"猜你喜欢" | 同上 | 首页推荐 |
| `onCardActivated(index)` | 卡片索引 | 打开 `Dialog` 播放；上报观看次数；挂 `SIG_closed` 记历史 | 双击/右键"播放"调 | 播放入口 |
| `onFavContextMenu(pos)` | 右键坐标 | 播放/下载/取消收藏 | 右键触发 | 收藏页 |
| `onHomeContextMenu(pos)` | 同上 | 收藏/编辑/下载/重新转码/删除 | 右键触发 | 首页 |
| `onHistoryActivated(index)` | 行索引 | 带 `position` 续播，关窗回写进度 | 双击历史行 | 观看历史 |
| `onHistoryContextMenu(pos)` | 右键坐标 | 继续播放/删除这条/清空 | 右键触发 | 观看历史 |
| `onLibraryContextMenu(pos)` | 右键坐标 | 播放/打开文件夹/从媒体库移除/删除文件 | 右键触发 | 本地媒体库 |
| `syncLiveUrlWithAccount(bool force)` | 是否强制重算 | 生成 `rtmp://…/u<uid>_<key>` 并写 QSettings | 登录成功、进设置页、开播前 | 直播 |
| `loadSettings()/saveSettings()` | - | 读写 QSettings（推流地址/服务器/画质/精确跳转） | 构造、点保存 | 设置 |
| `showListHint(view,text,visible)` | 列表、文案 | 在视口覆盖一层提示（空态/失败态） | 各页面 | 空态 |
| `eventFilter/dragEnterEvent/dropEvent` | Qt 事件 | 拖文件到窗口 → 加入上传/媒体库 | Qt 分发 | 拖拽上传 |

【推断】这个类过重是最大技术债：任何改动都可能误伤其他页面（本项目实际发生过两次：`loginSucceeded` 连接被后续编辑覆盖、`S2C_FAV_LIST` 的 case 被拆断）。

### 6.2 客户端：`Dialog`（播放器窗口）

| 函数 | 输入 | 输出/副作用 | 调用关系 | 所在流程 |
| --- | --- | --- | --- | --- |
| `playMedia(url, title, startSec)` | 地址（本地/HLS）、标题、起播位置 | `m_player->setFileName + start`，续播留给 `slot_getTotalTime` | 被 `VideoMenu::onCardActivated` 等调 | 打开视频 |
| `slot_getTotalTime(uSec)` | 总时长 | 设置进度条范围；若有续播目标则 `seek` | 被 `VideoPlayer::SIG_TotalTime` | 起播/续播 |
| `slot_setImage(QImage)` | 解码帧 | 交给 `ui->wdg_show`（OpenGL）显示 | 被 `SIG_getOneImage` | 渲染 |
| `slot_TimerTimeOut()` | - | 每 500ms 回写进度（带 `m_syncingProgress` 保护） | QTimer | 进度 |
| `slot_videoSliderValueChanged(v)` | 秒 | `m_player->seek(v*1e6)` | 用户拖动/点击 | 跳转 |
| `eventFilter` / `keyPressEvent` | Qt 事件 | 双击画面 → 全屏切换；Esc 退出全屏 | 双击/Esc | 全屏 |
| `closeEvent` | 关闭事件 | `emit SIG_closed(当前位置秒)` | 关窗 | 退出/记历史 |

### 6.3 客户端：`VideoPlayer`（播放核心）

| 函数/线程 | 输入 | 输出/副作用 | 调用关系 |
| --- | --- | --- | --- |
| `setFileName(path)` | 地址 | 记录地址，`open()` 里用 | Dialog |
| `play()/pause()/stop(wait)` | - | 置 `isPause`/`quit`，等线程退出 | Dialog 按钮 |
| `seek(pos 微秒)` | 目标位置 | 置 `seek_pos` + `seek_req=1`（不阻塞等待） | Dialog 进度条 |
| `getCurrentTime()` | - | 返回 `audio_clock`（微秒） | Dialog 定时器 |
| `run()`（读线程） | - | 打开输入 → 起视频线程/音频设备 → 循环 `av_read_frame` → 分发到队列 | `start()` 创建 |
| 视频线程（`run` 内） | - | 取包→解码→`sws_scale`→`QImage`→`SIG_getOneImage` | 自建线程 |
| `audio_callback` | SDL 要求长度 | 从 `audioq` 解码填 PCM，更新 `audio_clock` | SDL 回调 |
| `synchronize_video()` | 帧、pts | 修正 `video_clock`，返回本帧 pts | 视频线程 |
| `SendGetOneImage()` | `QImage` | `emit SIG_getOneImage` 跨线程给 UI | 视频线程 |

【事实】时钟策略：**音频当主时钟**，视频帧通过 `while(video_pts > audio_pts) SDL_Delay(5)` 追音频。这是 FFmpeg 教程（dranger/ffplay）的经典做法，也是本项目多数 seek/卡顿问题的根源。

### 6.4 客户端：`NetClient`（单例）

| 函数 | 输入 | 输出 | 说明 |
| --- | --- | --- | --- |
| `setEndpoint(host,port)` | 地址 | 重建连接 | 设置页保存后 |
| `login/registerAccount` | 手机号、口令、昵称 | 发帧；结果走 `loginSucceeded/loginFailed` 信号 | 鉴权 |
| `fetchVideoList(page,size,kw,cat)` | 分页参数 | `videoListReceived(page,total,items)` | 首页 |
| `fetchRecommend(exclude,size)` | 排除的 vid 列表 | `recommendReceived` | 首页推荐 |
| `uploadInit/Chunk/Finish` | 见 6.7 | `uploadInited/uploadChunkAcked/uploadFinished` | 上传 |
| `fetchFavList/fetchHistoryList` | 分页 | `socialListReceived(kind,items)`（kind 0=收藏 1=历史） | 收藏/历史 |
| `reportView(vid)` | vid | `viewReported(vid,views)` | 观看次数 |
| `reportHistory(vid,sec)` | vid、秒 | 无（单向） | 进度上报 |
| `deleteHistory(vid)` | vid（0=清空） | `historyDeleted` | 历史删除 |
| `retryVideo(vid,precise)` | vid、是否精确 | `videoRetried` | 重新转码 |

【事实】`NetClient` 用一个 `switch(frame.cmd)` 把 22 条应答分发给不同信号，UI 只连信号，不关心协议细节。

### 6.5 服务端：`Router`

| 函数 | 输入 | 输出 | 说明 |
| --- | --- | --- | --- |
| `dispatch(frame, session)` | 帧、连接 | 调对应 handler，未知命令回 1001 | 命令分发 |
| `requireAuth(frame, session, &uid)` | 帧 | bool（失败已回 1004/1007） | 鉴权前置，handler 里第一行 |
| `reply(session, cmd, obj)` | 连接、命令、JSON | 编码帧并写 socket | 统一回包 |
| `replyError(session, cmd, code, msg)` | 同上 + 错误码 | 回 `{code,message}` | 统一错误 |

### 6.6 服务端：各 handler 关键函数

| 函数 | 输入（JSON 字段） | 输出 | 关键逻辑 |
| --- | --- | --- | --- |
| `handleRegister` | `phone,authKey,nick` | `{uid,token,user}` | 手机号/摘要格式校验 → 昵称长度与**重名**校验 → pbkdf2 落库 → 建会话 |
| `handleLogin` | `phone,authKey` | `{token,user}` | 查库比对 hash → 生成 36 字节 token + `expire_at` |
| `handleVideoList` | `page,size,keyword,category` | `{page,total,items[]}` | `status=1` 才返回；关键词 LIKE；按时间倒序 |
| `handleRecommend` | `exclude[],size` | `items[]` | `ORDER BY RAND() LIMIT ?`，用 exclude 排除上一批，保证"刷新必换一批"；size 限 1–12 |
| `handleVideoDelete` | `vid` | `{vid}` | 校验属主（非本人回 1006）→ **先删库行**（级联删收藏/历史）→ 再删 HLS 目录、源文件、封面 |
| `handleViewReport` | `vid` | `{vid,views,counted}` | `views+1`，内存 5 分钟去重表 |
| `handleLiveList` | - | `items[]` | 从 `LiveRegistry` 取房间，拼 `/live-hls/<流名>.m3u8` |
| `handleInit` | `file,size,chunkSize,title,category` | `{uploadId,chunkTotal,chunkDone}` | 同文件同大小未完成 → 复用 uploadId（续传） |
| `handleChunk` | 二进制头 `uploadId,index,size` + 数据 | `{index,chunkDone}` | 查任务 → 校验序号连续/幂等 → 落 `/raw/<id>/` |
| `handleFinish` | `uploadId,precise` | `{vid,status}` | 按序合并 → 建 video 行 → **异步**入转码队列 |
| `handleFavToggle` | `vid` | `{fav:bool}` | 有则删无则插 |
| `handleHistoryReport` | `vid,position` | `{vid}` | `ON DUPLICATE KEY UPDATE position=GREATEST(...)`，回拖不回退 |
| `handleHistoryDelete` | `vid`（0=清空） | `{vid,removed}` | 删一条或清空 |

### 6.7 服务端：`Transcoder`

| 函数 | 输入 | 输出 | 说明 |
| --- | --- | --- | --- |
| `enqueue(vid,rawPath,category,precise)` | 视频、源文件、分类、是否精编 | 入队 | 单例，串行处理 |
| `startNext()` | - | 起 `QProcess(ffmpeg)` | 无标签占位同参数 |
| `onProcessFinished(code)` | 退出码 | 更新 `video.status`；失败置 2 | 成功后写 `hls_url`/`duration` |
| `onTimeout()` | - | 10 分钟强杀 | 防队列卡死 |

【事实】两套参数：

| 模式 | 关键参数 | 切片粒度 | 代价 |
| --- | --- | --- | --- |
| 默认 | `-c copy -hls_time 6` | 关键帧间隔（实测 5–8s） | 几乎 0 CPU |
| precise | `-c:v libx264 -preset veryfast -g 48 -keyint_min 48 -sc_threshold 0 -force_key_frames expr:gte(t,n_forced*2) -hls_time 2` | 2.000s | 重编码，慢 |

### 6.8 服务端：`AuthHttp` + `LiveRegistry`

| 函数 | 输入 | 输出 | 说明 |
| --- | --- | --- | --- |
| `AuthHttp::handleSocket` | HTTP 请求（GET/POST + query） | 200/403 | 路径 `/publish`、`/unpublish` |
| 内部流名校验 | `name` | bool | **末段**（最后一个 `_` 之后）必须等于 `publishKey` |
| `LiveRegistry::publishStarted/Stopped` | 流名 | 增删内存表 | 直播广场数据源 |
| `LiveRegistry::snapshot()` | - | 房间列表 | 被 `handleLiveList` 调 |

---

## 七、关键执行链路

### 7.1 启动与登录

```
main()
 ├─ 解析 argv（--shot/--play/--seek-test/--shot-live/--try-login）
 ├─ 非预览模式：loadlogin.exec()  ← 阻塞直到登录成功或取消
 │     └─ onLoginClicked → NetClient::login → 帧(0x0002)
 │           └─ 服务端 router → authhandler::handleLogin → 查库/pbkdf2 比对
 │                 └─ 回 {token,user} → NetClient::loginSucceeded(user)
 │                       └─ VideoMenu::refreshAccountState / syncLiveUrlWithAccount
 └─ VideoMenu 构造 → connectNav/setupCardViews/loadSettings → show()
```

【事实】`VideoMenu` 构造时就会发 `C2S_RECOMMEND` 与 `C2S_VIDEO_LIST`，所以首屏在登录框关闭后立刻有数据。

### 7.2 首页分页（列表 + 推荐 + 封面）

```
VideoMenu::loadHomeFeed(keyword)
  └─ NetClient::fetchVideoList(page=1,...)
        └─ 服务端 handleVideoList → SELECT ... LIMIT
              └─ S2C_VIDEO_LIST{page,total,items}
                    └─ onVideoListReceived → appendVideos(model)
                          └─ 每张卡 m_thumbs->request(cover)   // 异步下载
                                └─ ThumbnailLoader::ready(url,pixmap)
                                      └─ 回填 m_homeModel / m_favModel / m_liveModel 的 RolePixmap
滚动到底 → 再次 fetchVideoList(page+1)（由 sa_home 的滚动条 valueChanged 触发）
```

### 7.3 上传 → 转码 → 可播（最完整的一条链路）

```
VideoMenu::addUploadFiles(paths) → UploadManager::addFiles
  └─ start() → 逐个任务：
       ① NetClient::uploadInit(file,size,chunkSize,title,category)
            └─ 服务端 handleInit：校验分类白名单/磁盘余量 → 建 upload_task → 回 uploadId,chunkTotal
       ② 循环 uploadChunk(uploadId, index, data[≤1MiB])
            └─ 服务端 handleChunk：查任务 → 序号必须等于 chunk_done（幂等重复返回成功）→ 落盘
                 └─ 回 {index, chunkDone}
       ③ uploadFinish(uploadId, precise)
            └─ 服务端 handleFinish：按序合并分片 → INSERT video(status=0) → Transcoder::enqueue(...) → 立即回 {vid,status:0}
                 └─（异步）ffmpeg 跑完 → UPDATE video SET status=1,hls_url=...
       ④ 客户端轮询/重进列表 → 拿到 status=1 后即可播放
```

### 7.4 播放器解码循环（三线程模型）

```
VideoPlayer::start()
 └─ 读线程 run()
      ├─ avformat_open_input（HLS：先取 m3u8，再逐片取 .ts）
      ├─ 创建视频线程
      ├─ SDL_OpenAudioDevice + SDL_PauseAudioDevice(false)  // 音频回调开始跑
      └─ while(!quit):
            ├─ 有 seek_req → av_seek_frame + 两个队列塞 FLUSH 包 + 时钟对齐
            ├─ 队列超水位 → 延迟（但**有待处理 seek 时放行**）
            ├─ av_read_frame → 按 stream_index 入 videoq / audioq
            └─ EOF → 置 readFinished，**线程不退出**，继续待命

 视频线程：取包 → 解码 → sws_scale RGB → QImage → emit SIG_getOneImage
           同步：while(video_pts > audio_clock) 等 5ms
 音频回调：从 audioq 解码 → SDL 播放 → 更新 audio_clock（=主时钟）
```

### 7.5 一次跳转的完整时序（本项目修过的地方）

```
用户拖进度条 → Dialog::slot_videoSliderValueChanged(sec)
   └─ VideoPlayer::seek(sec*1e6)          // 只置标志，不阻塞 UI
        ├─ seek_req = 1
        └─ interrupt_callback 立刻返回 1  ← 打断阻塞中的 av_read_frame
读线程循环顶部：
   ├─ av_seek_frame(AVSEEK_FLAG_BACKWARD)  // 定位到目标前一个关键帧
   ├─ 两个队列塞 FLUSH 包（清解码器缓存）
   ├─ video_clock = audio_clock = seek_pos // ← 少一个就会出现"后跳要等"
   └─ seek_flag_video/audio = 1            // 丢弃关键帧到目标之间的帧
视频线程：遇到 FLUSH 包 → avcodec_flush_buffers → 继续解码
```

### 7.6 直播链路

```
LiveWindow::onStart
 ├─ PicInPic_Read 采集摄像头/桌面帧
 ├─ Audio_Read 采集 PCM
 └─ SaveVideoFileThread：H.264/AAC 编码 → av_interleaved_write_frame 推 rtmp://…/live/u<uid>_<key>
       └─ nginx-rtmp on_publish → HTTP GET 127.0.0.1:8081/publish?name=u<uid>_<key>
             ├─ 末段 == publishKey → 200 + LiveRegistry::publishStarted(name)
             └─ 否则 403 → nginx 断开推流
       └─ 同时 hls on → /var/media/livehls/<流名>.m3u8（3 秒切片，列表 30 秒）
其他客户端：C2S_LIVE_LIST → 拿到 http://host/live-hls/<流名>.m3u8 → 内置播放器播放
```

---

## 八、难点问题、原因分析与解决方案

> 这一节全部来自**本项目真实调试过程**，是最有价值的部分。

| # | 现象 | 根因 | 解决方案 | 代码位置 |
| --- | --- | --- | --- | --- |
| 1 | 拖动进度条后画面要等几秒才动 | ①`seek_req` 只在读循环顶部检查，而 `av_read_frame` 阻塞数秒；②队列满的节流分支 `continue` 排在 seek 检查**之前**，缓冲一满 seek 永远进不来；③seek 后只清 `video_clock` 不清 `audio_clock`，后跳要等音频时钟"追" | ①中断回调增加 seek 判断；②节流分支改成"有待处理 seek 就放行"；③两个时钟一起对齐到 `seek_pos` | `videoplayer.cpp` `interrupt_callback`、读循环、seek 分支 |
| 2 | 跳了三四次后彻底不响应 | EOF 判定只有 5 次连续失败，而 seek 后 demuxer 必然连续报错（`PES packet size mismatch`）→ 线程判"播放结束" | 阈值提到 40 次（≈2 秒）；EOF 后**不退出线程**，待命轮询等待 seek | `videoplayer.cpp` 读循环 EOF 分支 |
| 3 | 短视频几秒读完，之后再点跳转没反应 | 局域网 3 秒读完 82 秒视频，读线程到 EOF 直接 `break` 退出 | 只置 `readFinished`，线程继续轮询；读到新数据再清标志 | 同上 |
| 4 | 播放中每 0.5 秒画面一顿 | 定时器 `setValue()` 也会发 `valueChanged`，`sender()` 判断恒真 → 每 500ms 强制 seek 一次 | 加 `m_syncingProgress` 标志，明确区分"程序回写"和"用户拖动" | `dialog.cpp` |
| 5 | 播放量永远是 0 | 服务端**没有任何** `views+1` 的 SQL | 新增 `C2S_VIEW_REPORT`，播放即上报，5 分钟内同人同片去重 | `videohandler::handleViewReport` |
| 6 | 收藏页一直显示渐变占位（无封面） | 缩略图回调只回填 `m_homeModel`，收藏/直播的 model 从未被填 | 遍历三个 model 按 `RoleCoverUrl` 匹配回填 | `videomenu.cpp` `ThumbnailLoader::ready` 连接 |
| 7 | 收藏页卡片挤在页面下半部分 | `.ui` 里有个垂直 spacer 把列表顶下去 | 删除 spacer，并给列表纵向扩展 | `videomenu.ui` `page_fav` |
| 8 | 收藏页空白、日志显示"请求的是历史" | 给 `S2C_HISTORY_DELETE` 加 case 时把 `case S2C_FAV_LIST:` 拆断，收藏回包落进删除分支 | 把 `FAV_LIST` 与 `HISTORY_LIST` 合并回同一 case，用 `frame.cmd` 区分 kind | `netclient.cpp` |
| 9 | 直播工作室底部的 URL 栏消失 | `urlBar` 在布局里被压成**高度 0**（实测 `820x0`） | 给 `urlBar` 设 `minimumHeight 44` + 垂直 `Fixed` | `livewindow.ui` |
| 10 | 无法直播，推流立刻 I/O error | `on_publish` 要求流名末段 == `publishKey`，客户端默认推 `live/videopro` → 403 | 默认地址改为 `u<uid>_<key>`；流名规则写进 README | `videomenu.cpp`、`authhttp.cpp` |
| 11 | nginx 日志刷 `cleanup unlink failed`，点播分片差点被删 | 直播 `hls_path` 与点播 `/var/media/hls` 混用，nginx 清理逻辑按 30 秒窗口删"过期"文件 | 直播切片独立到 `/var/media/livehls` + `location /live-hls/`，接口地址同步改 | `nginx.conf`、`videohandler::handleLiveList` |
| 12 | 登录了但界面显示"未登录"、推流地址不跟随账号 | `loginSucceeded` 的两条 `connect` 在某次编辑中被覆盖丢失 | 补回连接，并把"按账号生成推流地址"做成登录后的强制同步 | `videomenu.cpp` 构造 |
| 13 | 注册页输入框挤在一起 | 窗口固定 380×410，塞不下 4 个输入框，布局把间距压成 0 | 窗口 470 高、输入框 40 高、间距 12 | `loadlogin.ui` |
| 14 | 跳转位置不准（跳 12s 落在 11.4s） | `-c copy` 无法插入关键帧，切片只能切在源关键帧上 | 提供「精确跳转」重编码模式（强制 2 秒关键帧） | `transcoder.cpp` |

**共性教训**（值得写进学习笔记）：

1. 有阻塞 IO 的线程，任何"外部请求"都必须有**打断手段**（interrupt callback / 超时 / 队列可中断等待）。
2. 生产者-消费者的"暂停读取"分支，**不能把控制命令（seek/quit）一起挡住**。
3. 音视频同步里，主时钟的**所有副本**（audio_clock/video_clock）在 seek 时必须一起重置。
4. UI 与网络分层不彻底时，`connect` 会被后续编辑悄悄覆盖 —— 大文件里改连接建议用"锚点+唯一上下文"整段替换。
5. `.ui` 改动后必须校验 XML（`ET.fromstring`），手写节点极易切坏结构。

---

## 九、学习重点与阅读顺序

### 9.1 三条路线

| 路线 | 目标 | 顺序 | 预计 |
| --- | --- | --- | --- |
| A. 快速理解（面试/汇报） | 讲清架构与亮点 | `README.md` → `protocol.h`（命令表）→ `router.cpp`（分发）→ `docs/code-review.md` | 40 分钟 |
| B. 通读源码（学习为主） | 掌握 C/S 全链路 | 见下方 6 步 | 2–3 天 |
| C. 动手改造 | 加功能/修 bug | B 完成后从「上传链路」或「播放器」切入 | 按需 |

### 9.2 推荐精读顺序（B 路线）

1. **协议层**：`shared/protocol/protocol.h` + `protocol.cpp`
   重点看 `FrameDecoder::feed()` 如何处理半包/粘包、长度上限为什么是 2MiB。
2. **服务端骨架**：`core/router.cpp` → `core/clientsession.cpp` → `main.cpp`
   理解"一个命令号一个函数"的分发模型、`requireAuth` 的统一鉴权位置。
3. **最简单的一条业务**：`handler/authhandler.cpp` 的注册/登录
   看清"校验 → 落库 → 建会话 → 回包"的固定套路，后面所有 handler 都是这个形状。
4. **客户端网络**：`net/netclient.cpp`
   看 `sendFrame` 与那个大 `switch`：请求怎么发、应答怎么变成信号。
5. **上传 + 转码**（业务最完整）：`uploadmanager.cpp` → `uploadhandler.cpp` → `transcoder.cpp`
   注意"异步转码 + status 状态机 + 精确模式参数"。
6. **播放器**（最难，建议最后）：`videoplayer.cpp` 的 `run()` → `synchronize_video()` → `dialog.cpp`
   先看懂"读线程/视频线程/音频回调"三者的数据流，再看 seek 与同步；配合第八节 #1–#4 的问题一起看，收获最大。

### 9.3 建议重点掌握（按投入产出比排序）

| 优先级 | 内容 | 为什么 |
| --- | --- | --- |
| ★★★ | FFmpeg 解码三件套 + 时钟同步 + seek | 播放器的核心，也是所有卡顿问题的来源 |
| ★★★ | 自定义协议的分帧与分发 | 换成任何语言/框架都通用 |
| ★★☆ | HLS 原理与切片参数 | 决定"能不能秒开/能不能精确跳" |
| ★★☆ | 分片上传的状态机与幂等 | 大文件传输的标准解法 |
| ★☆☆ | Qt 信号槽跨线程、QSettings、模型/委托 | Qt 桌面开发基本功 |
| ★☆☆ | nginx-rtmp 配置与 on_publish | 直播链路的最小可用样板 |

---

## 十、附录

### 10.1 协议命令表（全文，事实）

| 命令 | 值 | 方向 | 说明 |
| --- | --- | --- | --- |
| REGISTER | 0x0001 | C→S | 注册（phone/authKey/nick） |
| LOGIN | 0x0002 | C→S | 登录 |
| LOGOUT | 0x0003 | C→S | 登出 |
| HEARTBEAT | 0x0004 | C→S | 心跳 |
| VIDEO_LIST | 0x0010 | C→S | 分页列表（keyword/category） |
| VIDEO_DETAIL | 0x0011 | C→S | 详情 |
| FAV_TOGGLE | 0x0020 | C→S | 收藏切换 |
| FAV_LIST | 0x0021 | C→S | 收藏列表 |
| HISTORY_REPORT | 0x0030 | C→S | 上报进度 |
| HISTORY_LIST | 0x0031 | C→S | 历史列表 |
| HISTORY_DELETE | 0x0032 | C→S | 删一条/清空 |
| UPLOAD_INIT | 0x0040 | C→S | 上传初始化 |
| UPLOAD_CHUNK | 0x0041 | C→S | 分片（原始帧） |
| UPLOAD_FINISH | 0x0042 | C→S | 合并 + 入转码队列 |
| VIDEO_UPDATE | 0x0043 | C→S | 编辑元数据 |
| VIDEO_DELETE | 0x0044 | C→S | 删除视频 |
| VIDEO_RETRY | 0x0045 | C→S | 重新转码（可 precise） |
| VIEW_REPORT | 0x0046 | C→S | 观看次数 +1 |
| LIVE_LIST | 0x0050 | C→S | 直播广场 |
| RECOMMEND | 0x0060 | C→S | 推荐 |
| （响应） | `\|0x8000` | S→C | 命令号最高位置 1 |

错误码：`1001` 参数错、`1002` 手机号已注册、`1003` 账号或密码错、`1004` token 无效、`1005` 服务端异常、`1006` 视频不存在、`1007` 上传状态异常。

### 10.2 数据库表（事实）

| 表 | 主键 | 关键字段 | 关联 |
| --- | --- | --- | --- |
| `user` | id | phone(唯一)、pwd_hash、pwd_salt、nick | - |
| `session_token` | token | uid、expire_at | → user 级联删 |
| `video` | id | uid、title、cover、category、duration、raw_path、hls_url、status(0/1/2)、views | → user 级联删 |
| `favorite` | (uid,vid) | created_at | 双外键级联 |
| `watch_history` | (uid,vid) | position(秒)、updated_at | 双外键级联 |
| `upload_task` | upload_id | uid、chunk_total、chunk_done、status(0/1/2) | - |

### 10.3 服务端媒体目录（事实）

```
/var/media/
├── categories/<分类>/<vid>.mp4      源文件
├── hls/<分类>/<vid>/index.m3u8      点播切片（seg_000.ts…）
├── livehls/<流名>.m3u8              直播切片（nginx-rtmp 产出）
├── cover/<vid>.jpg                  封面（ffmpeg 抽帧）
├── live/                            直播录像（record all）
└── raw/<uploadId>/                  上传临时分片
```

### 10.4 调试入口速查（事实）

| 入口 | 用法 | 用途 |
| --- | --- | --- |
| `--shot <png> <page>` | 自动登录并截指定页 | UI 回归 |
| `--shot-register <png>` | 截注册页 | UI 回归 |
| `--play <url> <png>` | 播放并截帧 | 播放链路 |
| `--seek-test <url> "5,30,60"` | 依次跳到指定秒，打印耗时 | 跳转性能 |
| `--shot-live <png>` | 截直播工作室 | 采集/布局 |
| `VP_SEEK_DEBUG=1` | 打印 request/applied/first frame | 定位 seek 卡顿 |
| `VP_QUEUE_DEBUG=1` | 打印队列水位心跳 | 定位读线程阻塞 |

---

*文档基于 commit `794d49b` 生成；如代码有更新，请以函数名搜索定位，而非依赖行号。*
