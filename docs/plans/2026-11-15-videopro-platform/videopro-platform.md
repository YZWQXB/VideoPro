# 音视频平台（VideoPro + MediaServer）实施计划

**Created:** 2026-11-15
**Status:** Done
**Source Spec:** `E:/MediaPro/音视频平台-扩展版.xmind`（244 主题，2026-11-12 版）

---

## Overview

**Goal:** 在「播放器内核 + 直播推流 + 仿 B 站界面 + RTMP 通道」这条已验证的链路上，补齐账号、内容目录、上传转码、收藏历史、直播接入五条业务线，交付一个客户端与 VM 服务端可以端到端跑通的完整平台。

**Architecture:** 三个可执行工程 + 一个共享库。客户端只负责界面与播放，服务端只负责协议、数据与转码调度，两边靠一份 `shared/protocol` 对齐分帧格式，避免"两边各写一套协议"。

```
Windows 宿主机                          Ubuntu VM
┌────────────────────┐                ┌──────────────────────────┐
│ VideoPro (Qt GUI)  │──TCP 9000─────▶│ MediaServer (QtCore)     │
│  ├ 界面 / 列表      │                │  ├ 分帧路由 / handler     │
│  ├ VideoPlayer     │──HTTP 80──────▶│  ├ nginx-rtmp 1935       │
│  └ 本地 SQLite      │◀─HLS/media─────│  ├ /var/media (raw+hls)  │
├────────────────────┤                │  └ MySQL 8               │
│ recordvideo (推流)  │──RTMP 1935────▶│                          │
└────────────────────┘                └──────────────────────────┘
          │                                      ▲
          └────── shared/protocol（分帧+错误码）──┘
```

**Tech Stack:** Qt 5.12.11 MinGW 32-bit / C++11 / FFmpeg 4.2.2 / SDL2 2.0.10 / OpenCV 4.2.0 / MySQL 8 / nginx-rtmp / HLS

---

## 传输分层（先定死，后面所有任务都按这个来）

| 通道 | 协议 | 承载内容 | 端口 |
| --- | --- | --- | --- |
| 业务控制 | 自定义 TCP 分帧（4 字节长度 + 2 字节命令 + JSON） | 注册登录、会话、列表、收藏、历史、上传分片 | 9000 |
| 媒体分发 | HTTP | HLS 切片（`.m3u8`/`.ts`）、封面图 | 80 |
| 直播推流 | RTMP | 推流与拉流 | 1935 |
| 推流鉴权 | HTTP 回调 | nginx `on_publish` → MediaServer | 8081（只监听 127.0.0.1） |

控制面走 TCP 长连接是为了后面能扩成"服务端主动推送"（弹幕、开播通知）；媒体面走 HTTP 是为了让 nginx 直接吐切片、将来能换 CDN，不用改客户端。

---

## Phases

### Phase 1: 协议层、TCP 网关与账号闭环
**File:** [phase-1-protocol-and-auth.md](phase-1-protocol-and-auth.md)
**Goal:** 共享分帧协议 + 可运行的 MediaServer + 真实注册登录（口令用摘要传输、PBKDF2 落库）
**Tasks:** 4（协议与测试 / 服务端骨架与建表 / 四个 auth handler / 客户端接入）
**Status:** Done
**Completion:** √

### Phase 2: 内容目录、信息流与播放闭环
**File:** [phase-2-catalog-and-playback.md](phase-2-catalog-and-playback.md)
**Goal:** 首页与短视频换 `QListView` + 自绘卡片，数据来自 `video` 表；双击播放 HLS；搜索与电视频道页可用
**Tasks:** 5（元数据接口 / 列表化 / 播放页 / 搜索 / 电视频道）
**Status:** Done
**Completion:** √

### Phase 3: 上传、转码与点播闭环
**File:** [phase-3-upload-and-transcode.md](phase-3-upload-and-transcode.md)
**Goal:** 分片上传 → 合并 → ffmpeg 转 HLS → 首页立刻可播
**Tasks:** 4（服务端接收合并 / 转码与 nginx 路由 / 客户端上传队列 / 端到端验证）
**Status:** Done
**Completion:** √

### Phase 4: 本地媒体库、收藏、历史与续播
**File:** [phase-4-library-fav-history.md](phase-4-library-fav-history.md)
**Goal:** 本地库走 SQLite，收藏/历史走 MySQL，播放进度可存可续
**Tasks:** 3（本地库与扫描线程 / 社交接口 / 两个页面接数据与续播）
**Status:** Done
**Completion:** √

### Phase 5: 直播接入与推流鉴权
**File:** [phase-5-live.md](phase-5-live.md)
**Goal:** 一键开播、错误密钥被拒、直播页列出在播房间并能拉流（recordvideo 已并入 `VideoPro/live/`）
**Tasks:** 3（直播模块合入 / on_publish 鉴权与房间表 / 工作室入口与直播列表）
**Status:** Done
**Completion:** √

### Phase 6: 加固、部署与验收
**File:** [phase-6-hardening-and-deploy.md](phase-6-hardening-and-deploy.md)
**Goal:** 心跳重连、systemd 托管、换机可跑、15 条验收单全绿
**Tasks:** 3（心跳重连 / 部署 / 文档与验收）
**Status:** Done
**Completion:** √

阶段之间是硬依赖：Phase 2 的列表依赖 Phase 1 的会话，Phase 3 的上传要写 Phase 2 的 `video` 表，Phase 4 的收藏引用 Phase 3 产生的 `vid`，Phase 5 的直播卡片复用 Phase 2 的 delegate。**不要跳阶段做**——每个 phase 结束时都应该是"能跑起来、能演示"的状态。

---

## Files and Responsibilities

### 新建：共享层

| 文件 | 职责 | 约束 |
| --- | --- | --- |
| `shared/protocol/protocol.h` | 帧结构、命令码、错误码、`FrameDecoder` 声明 | 只依赖 QtCore，禁止出现 QWidget |
| `shared/protocol/protocol.cpp` | 帧编解码与增量解包 | 两端共用，改一处必须两端同时重编 |

### 新建：服务端 `MediaServer/`

| 文件 | 职责 | 约束 |
| --- | --- | --- |
| `MediaServer.pro` | 服务端工程定义 | `QT = core network sql`，不含 widgets |
| `main.cpp` | 读配置 → 连库 → 监听 9000 → 起 8081 鉴权 | 连库失败必须 `qFatal` 退出，不许带病运行 |
| `config.ini` | 端口、MySQL 账号、媒体根目录、推流密钥 | 不进版本库（放 `config.ini.example` 更安全，见 Phase 1） |
| `core/server.h/.cpp` | `QTcpServer` 子类，accept 后建会话 | 不处理业务，只做连接生命周期 |
| `core/clientsession.h/.cpp` | 每连接的读缓冲、解帧、超时断开 | 持有 `FrameDecoder`，不持有 SQL |
| `core/router.h/.cpp` | `cmd → handler` 映射表 | 未知 cmd 回 `ERR_BAD_PARAM` 并记日志，**不静默丢弃** |
| `handler/authhandler.*` | 注册 / 登录 / 登出 / 心跳 | 密码只存 PBKDF2 摘要 + 盐 |
| `handler/videohandler.*` | 列表（分页/分类/关键字）、详情 | 分页上限 50 条 |
| `handler/socialhandler.*` | 收藏增删查、历史上报与查询 | 所有写操作先验 token |
| `handler/uploadhandler.*` | 分片接收、合并、入库、触发转码 | 分片索引必须连续 |
| `service/transcoder.*` | `QProcess` 调 ffmpeg 转 HLS，完成回写 DB | 转码中 video.status=0，成功后置 1 |
| `http/authhttp.*` | 极简 HTTP 服务，供 nginx `on_publish` 回调 | 只支持 GET，返回 200/403 纯文本 |
| `http/liveregistry.h/.cpp` | 在播房间内存表（publish 写入，done 移除） | 6 小时未结束视为僵尸，查询时过滤 |
| `db/db.h/.cpp` | `QSqlDatabase` 打开/重连/错误上报 | 单线程一条连接，跨线程前必须改造 |
| `db/schema.sql` | 建库建表语句 | 与 `docs/protocol.md` 的表结构保持一致 |

### 修改 / 新建：客户端 `VideoPro/`

| 文件 | 动作 | 职责 |
| --- | --- | --- |
| `VideoPro.pro` | 修改 | 加 `QT += network sql`、`INCLUDEPATH += ../shared/protocol`、编译共享 cpp |
| `net/apicontract.h` | 新建 | `VideoItem` / `UserInfo` / `VideoPage` 结构 + JSON 互转 |
| `net/netclient.h/.cpp` | 新建 | 单例；连接、登录、注册、列表、收藏、历史、上传、心跳、重连 |
| `ui/theme.h` | 新建 | delegate 自绘用的颜色常量（与 `style.qss` 同源，注释对齐） |
| `ui/videocarddelegate.h/.cpp` | 新建 | 卡片绘制：封面 16:9、标题两行省略、时长角标、播放量 |
| `locallibrary.h/.cpp` | 新建 | 本地媒体库 SQLite（路径/时长/进度） |
| `scanthread.h/.cpp` | 新建 | 目录扫描工作线程，时长在子线程用 avformat 取 |
| `net/thumbnailloader.h/.cpp` | 新建 | 封面异步下载 + 内存/磁盘缓存 |
| `loadlogin.cpp/.h` | 修改 | `onLoginClicked()` 从"直接 accept"改为"发请求，成功才 accept" |
| `videomenu.cpp/.h` | 修改 | 页面接数据、卡片双击播放、上传队列、设置持久化 |
| `videomenu.ui` | 修改 | 首页/短视频/直播/收藏四处静态卡片换成 `QListView`；新增上传行与加载态提示 |
| `dialog.cpp/.h` | 修改 | 新增 `playMedia(url, title)`，去掉写死的 `_DEF_PATH` |
| `live/*`（13 个文件） | 新增 | 原 recordvideo 全部功能：采集/合成/编码/推流/工作室/摄像头预览 |
| `resources/style.qss` | 修改 | 补 `[role="loading"]`、列表容器、上传行状态样式 |

### 新建：测试与工具 `tests/`

| 文件 | 职责 | 运行位置 |
| --- | --- | --- |
| `tests/protocol_test/protocol_test.pro` | QtTest 工程 | 宿主机（也能在 VM 编） |
| `tests/protocol_test/tst_protocol.cpp` | 分帧、粘包、半包、超长帧用例 | 同上 |
| `tests/client_stub/client_stub.pro` | CLI 工程定义（`QT = core network`） | 宿主机 |
| `tests/client_stub/main.cpp` | 无界面 CLI，手动发命令看回包（子命令随阶段扩展） | 宿主机，用于服务端联调 |

`recordvideo` 只改 `main.cpp` 与 `livewindow.*`（支持 `--rtmp <url>`），不动采集与编码链路——那段在本计划开始前就已经跑通（桌面+摄像头+画中画+麦克风，h264+aac 双流），不该重写。

---

## Interface Implementation Map

现有界面是 v2 设计契约（`VideoPro/docs/ui-review-v2.md`），本计划只做「接数据」，不改视觉方向。

| 设计决策（来自 v2） | 实现位置 | 本计划哪一步接上 | 验证方式 |
| --- | --- | --- | --- |
| 登录窗 380×410，单行 `#lb_tip` 红/绿提示 | `loadlogin.ui` 保持 | Phase 1 Task 4：提示改为服务端 code 映射 | 断服务时看红字文案 |
| 首页 3 列卡片、封面 16:9、hover 粉描边 | 现为 6 个静态 `QFrame` | Phase 2 Task 2：换 `QListView` + `VideoCardDelegate`，hover 由 delegate 绘制 | 截图对比 `screenshots/ui-v2/02_home.png` |
| 卡片标题两行、次级信息弱文字 | `QLabel[role="cTitle"]` / `[role="cMeta"]` | delegate 里用 `theme.h` 同色值 | 长标题不截断成单行 |
| 短视频整宽卡片（封面 200 高） | `shortcard_*` | Phase 2 Task 2：换列表，保留整宽单列布局 | 截图对比 `05_short.png` |
| 收藏/历史/媒体库空态提示 | `#lb_tableHint` | Phase 4：有数据时自动隐藏（已实现 rowsInserted 联动） | 插数据后提示消失 |
| 上传页拖拽区 + 队列表格 + 总进度 | `frm_dropArea`/`tw_upload`/`pg_overall` | Phase 3 Task 3 | 拖 10MB 文件进度走满 |
| 设置页服务器地址/端口/推流地址 | `le_serverIp`/`sb_serverPort`/`le_rtmpUrl` | Phase 1 Task 4 存 QSettings，Phase 5 读 | 改端口重启仍生效 |
| 状态栏网络/账号/推流三项 | `lb_netStatus` 等 | Phase 6 Task 1 接心跳状态 | 杀服务端看文案变化 |
| 深色主题、响应式断点 | 明确非目标 | — | 见本文件 Deferred Decisions |

新增的加载态：`lb_tableHint` 之外再加一个 `QLabel[role="loading"]`，文案「加载中…」，与空态互斥显示。这是唯一新增的视觉元素，其余全部沿用 v2。

---

## 与导图的差异（已决定，不是遗漏）

五处偏离 `xmind` 原文，理由和回退路径都写在这里，评审时可以单独否掉：

1. **上传走 TCP 分片，不是 HTTP multipart。**
   导图 2.1 写的是「HTTP multipart / 分片合并」。改成复用 TCP 分帧，是为了不必在 Qt 里手写一个能解析 multipart 边界的 HTTP 服务端（`QHttpServer` 在 Qt 5.12 不存在）。帧体用 `JSON 头 + \n + 二进制`，零编码膨胀。
   *回退成本*：若坚持 HTTP，Phase 3 Task 1 换成 `QTcpServer` 手写 `POST /upload`，路由只三条，改动集中在一个文件。

2. **服务端是单线程事件循环，不是 epoll/Reactor。**
   导图写「`QTcpServer` 原型 → epoll/Reactor」。MVP 阶段用 `QTcpServer` 异步事件驱动，单机几十连接足够；`core/clientsession` 已按「每连接独立缓冲」设计，将来换 epoll 只需替换 `core/server`。

3. **协议代码抽到 `shared/protocol`，不放进 `common.h`。**
   导图「共享基础」只有 `common.h` 常量与 `MyOpenGLWidget`。协议必须两端逐字节一致，放共享目录 + 两端同时编译，比复制两份安全。

4. **视频元数据也走 TCP，不走 HTTP。**
   导图 2.1 把「视频元数据接口」写成 HTTP JSON。既然登录、会话、收藏都在一条 TCP 长连接上，列表也放上去，只有一个控制面，少一个端口、少一套鉴权。静态资源（HLS、封面）仍走 nginx 的 HTTP。

5. **网络层暂留在 GUI 线程。**
   导图 1.5 要求「网络/编解码在工作线程」。当前 `QTcpSocket` 是异步的，读回调本身不阻塞；真正耗时的编解码一直在 `VideoPlayer` 线程里。硬加一个网络线程只会引入跨线程队列。**若 Phase 6 压测出现列表滚动卡顿，再把 `NetClient` 迁到 `QThread`**，接口不变。

---

## 测试策略

只有 Phase 1 的协议层是纯函数、值得上自动化测试（`tests/protocol_test`，6 个用例），因为它是两端唯一的硬契约，出错代价最高。

Phase 2–6 的验证以「可复现的手工步骤 + 判据表」为主，理由：这些功能依赖真实视频、真实摄像头、真实 nginx 与 VM，自动化成本远高于收益。每个任务都给了明确的判定条件（条数、状态码、截图对比基准），失败时能立刻定位到哪一步。`tests/client_stub` 是为服务端联调准备的 CLI，用来替代写自动化集成测试。

---

## Dependencies

- **VM 侧**（Phase 1 Task 2 之前必须就绪）：
  `sudo apt-get install -y build-essential qtbase5-dev qtbase5-dev-tools libqt5sql5-mysql mysql-server ffmpeg`
  校验：`qmake -v` 有输出、`systemctl is-active mysql` 为 `active`、`ffmpeg -version` 有输出。
- **共享目录**：VM 需挂载 `E:/MediaPro`，`vmhgfs-fuse .host:/ /mnt/hgfs -o allow_other`，计划里统一写作 `/mnt/hgfs/MediaPro`。源码在宿主机改、在 VM 里编（必须 Linux 产物）。
- **nginx**：Phase 1 沿用现有 `/tmp/hls`；Phase 3 Task 2 改为 `/var/media/hls`，改前先 `cp nginx.conf nginx.conf.bak-$(date +%Y%m%d-%H%M%S)` 并 `nginx -t`。
- **MySQL**：库名 `videopro`，账号 `vp`，只授权本机；root 密码不写进任何客户端配置。
- **客户端构建命令**（已验证）：
  ```bash
  cd E:/MediaPro/VideoPro/build/Desktop_Qt_5_12_11_MinGW_32_bit-Debug
  export PATH="/e/qt/5.12.11/mingw73_32/bin:/e/qt/Tools/mingw730_32/bin:$PATH"
  qmake.exe ../../VideoPro.pro -spec win32-g++ && mingw32-make.exe -f Makefile.Debug -j4
  ```
- **服务端构建命令**（VM 内）：`cd /mnt/hgfs/MediaPro/MediaServer && qmake && make -j4`

---

## Success Criteria

- [ ] 客户端注册 → 登出 → 再用同账号登录，MySQL 里 `user.pwd_hash` 不是明文、不是原文 SHA-256
- [ ] 首页/短视频/搜索三处列表数据全部来自 `video` 表，不是 `.ui` 里的硬编码文案
- [ ] 上传 1 个 ≥5MB 的 mp4，转码完成后能在客户端播放，`ffprobe` 确认 h264 + aac
- [ ] 收藏、历史、本地媒体库三处刷新后数据仍在（分别来自 MySQL 与 SQLite）
- [ ] `recordvideo --rtmp rtmp://<VM-IP>:1935/live/<key>` 能开播，客户端直播页能拉到；错误 key 被 403 拒绝
- [ ] 杀掉 MediaServer，客户端状态栏显示断线并按 1/2/4/8/16s 退避重连；重启后自动恢复
- [ ] VM 重启后 `nginx` 与 `mediaserver` 都由 systemd 拉起，客户端无需手工操作即可登录
- [ ] `tests/protocol_test` 全部用例通过，且在宿主机与 VM 上结果一致

---

## Deferred Decisions

| 决定 | 为何可以后置 | 当前默认做法 |
| --- | --- | --- |
| 弹幕 | 导图标注为「规划」，且依赖播放器时间轴改造 | 不实现；`C2S_DANMAKU_*` 命令码预留但不注册 handler |
| 多码率自适应 | 需要多套切片与 master playlist，单机 CPU 吃紧 | 只出 720p 单码率，`hls_time 6` |
| Redis 缓存 | 单机数据量小，MySQL 查询已在毫秒级 | 不用；在线人数从服务端内存 `LiveRegistry` 读 |
| 对象存储 | 单机磁盘够用 | 落 VM 本地 `/var/media` |
| 深色主题 | 不是当前目标 | 只有浅色，`style.qss` 单套变量 |
| 客户端 ≤1100 宽响应式 | 窗口已缩到 1040×680，暂不做断点 | 最小 900×600，卡片列数按宽度在 2–4 之间算 |
| 密码重置 / 短信验证码 | 需要第三方短信服务 | 不做；注册后立刻可登录 |
| 播放器窗口固定 1460×817 | 现有 `applyDefaultWindowSize()` 已写死，改它会牵动进度条布局 | 保持原尺寸；屏幕小于该尺寸时贴左上角（现有逻辑已处理） |
| 转码完成主动推送 | 需要长连接推送通道，改造成本高于收益 | 客户端上传完成后 10 秒轮询一次列表 |
| per-user 推流 token | 需要「登录 → 签发 stream key」的完整流程 | 共享 `publishKey`，够用且能挡住误推 |
| 真实电视频道源 | 没有稳定公开的直播源 | 用 `video` 表 `category='tv'` 的记录占位，交互与真实源一致 |
| 电视页内嵌渲染 | 需要把 `VideoPlayer` 的输出目标从 `Dialog::wdg_show` 改成可插拔接口 | 点频道开独立播放器窗口，`lb_tvScreen` 只当占位 |
| 视频详情页（简介/评论/相关推荐） | 需要评论表与新的页面布局 | 只有播放器标题栏一行「标题 · 作者 · 播放量」 |
| 直播存档入库 | 需要把 flv 走一遍与上传相同的转码流程 | nginx 只落 `/var/media/live/*.flv`，不登记到 `video` 表 |
| HLS 切片清理 | 单机磁盘短期不会满 | Phase 6 用 `systemd timer` 清 7 天前的切片目录 |
