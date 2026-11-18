# Phase 5：直播接入与推流鉴权

**Goal:** 点「直播工作室」能拉起推流端并开播，直播页能列出正在播的房间并拉流播放；错误推流密钥被服务端拒绝。
**Prerequisites:** Phase 3 的 nginx `/hls` 路由已生效；`recordvideo` 能独立开播（已验证过）；Phase 1 的 token 可用。
> **执行修订（2026-11-15）**：recordvideo 不再作为独立 exe 存在，其全部功能已并入 `VideoPro/live/`，以 VideoPro 为唯一主体。
> 原 Task 1 的"命令行 `--rtmp` 参数"因此作废，改为"合并 + 集成验证"，详见 `docs/specs/record-merge-analysis.md`。

**Deliverables:** `VideoPro/live/` 直播模块（已合入）；`authhttp` 8081 回调服务；`LIVE_LIST` 接口；主界面两个直播入口；直播页列表化。

> **执行记录（2026-11-15）**
>
> | 项 | 计划 | 实际 |
> | --- | --- | --- |
> | 鉴权回调 | 只支持 GET | nginx-rtmp 的 `on_publish` 默认用 **POST**（参数在 form body 里），必须按 `Content-Length` 等 body 收全再解析 |
> | 房间表 | 内存 `LiveRegistry` | 已实现；`publish` 写入、`publish_done` 移除，超过 6 小时未结束的视为僵尸过滤掉 |
> | 直播页 | 静态 `livecard_*` | 换成 `lv_live` + delegate，靠 `RoleLive` 画「直播中」角标 |
>
> 验证证据：错误 key 推流 → ffmpeg 报 `Input/output error`（403 拒绝）；
> 正确 key → 日志 `[live] publish started` + HLS 200 + `LIVE_LIST` 返回 1 条 + `p5_live.png` 显示角标卡片；
> 客户端 `--push` 推流成功，工作室标题显示「直播中 00:00:04」（`p5_push.png`）。

**Interface Decisions Implemented:** 直播页 `livecard_*` 换成与首页同款 `QListView`，卡片右上角增加红色「直播中」角标（`#FB7299` 底、白字 11px），其余视觉不变；`pb_goLive` 保持粉色主按钮。

---

## Task 1: 直播模块合入客户端

**Goal:** 把 recordvideo 的采集、合成、编码、推流全部搬进 VideoPro，主界面点「开始直播」直接拉起工作室，不再依赖外部 exe。

**Files:**
- Create: `VideoPro/live/livewindow.h/.cpp/.ui`
- Create: `VideoPro/live/camerawindow.h/.cpp/.ui`
- Create: `VideoPro/live/picinpic_read.h/.cpp`
- Create: `VideoPro/live/audio_read.h/.cpp`
- Create: `VideoPro/live/savevideofilethread.h/.cpp`
- Create: `VideoPro/live/common.h`
- Modify: `VideoPro/VideoPro.pro`（multimedia、OpenCV、live 源码与 FORMS、DLL 部署）
- Modify: `VideoPro/videomenu.h/.cpp`（两个入口 + 设置持久化）
- Modify: `VideoPro/main.cpp`（`--live` / `--shot-live` 调试入口）

**Steps:**

- [x] 备份并清理旧副本：`VideoPro/` 根目录的 `picinpic_read.*`、`savevideofilethread.*` 是未编译的旧版，移到 `/tmp/videopro_legacy/`，新版统一放 `live/`。

- [x] 拷贝 13 个源文件到 `live/`（不含 `opengl/`、`main.cpp`、`resources.qrc`——`opengl` 复用 VideoPro 已有的同款控件）。

- [x] `LiveWindow` 四处调整：`setStreamUrl()`、`isLiving()`、`SIG_liveStateChanged()`、QSettings 统一到 `VideoPro/client`、析构补 `delete m_cameraWindow`、标题改 `VideoPro - 直播工作室 · <状态>`。

- [x] `VideoPro.pro`：

```qmake
QT += core gui network sql multimedia
OPENCV_DIR = $$PWD/../res/opencv
INCLUDEPATH += $$PWD/live $$OPENCV_DIR/include
LIBS += -L$$OPENCV_DIR/lib -lopencv_core420 -lopencv_imgproc420 -lopencv_videoio420
```
  部署脚本补 `-Dir3 '$$OCV_BIN'`。

- [x] `videomenu.cpp` 两个入口共用 `onStartLiveStudio()`：按需 `new LiveWindow`、`WA_DeleteOnClose`、已存在则 `raise()`，并把设置页 `le_rtmpUrl` 传进去。

- [x] 编译并出图验证：

```bash
cd E:/MediaPro/VideoPro/build/Desktop_Qt_5_12_11_MinGW_32_bit-Debug
export PATH="/e/qt/5.12.11/mingw73_32/bin:/e/qt/Tools/mingw730_32/bin:$PATH"
qmake.exe ../../VideoPro.pro -spec win32-g++ && mingw32-make.exe -f Makefile.Debug -j4
./debug/VideoPro.exe --shot-live E:/MediaPro/screenshots/merge_live.png
```
  Expected: 零错误；截图里能看到摄像头下拉（默认设备）、录音下拉（当前设备名）、声音/摄像头/桌面三个开关、URL 栏、开始/结束按钮。

- [ ] **推流端到端验证（待 VM 可达）**：

```bash
# 推 20 秒后拉流确认双流
./debug/VideoPro.exe --live          # 点「开始」，地址用设置页里的 rtmp://<VM-IP>:1935/live/videopro
ffprobe -v error -show_entries stream=codec_name,width,height rtmp://<VM-IP>:1935/live/videopro
```
  Expected: `h264 1280x720` + `aac`，推流期间工作室标题显示计时。

**Security/Boundary Notes:** 工作室是独立窗口，关闭后必须释放摄像头与麦克风（`closeEvent` 已调用 `slot_closeVideo` / `UnInit`），否则再次打开会拿到被占用的设备。

---

## Task 2: 推流鉴权（nginx on_publish → 8081）

**Goal:** 密钥不对推不上；密钥对了服务端登记房间，直播页能看到。

**Files:**
- Create: `MediaServer/http/authhttp.h/.cpp`
- Create: `MediaServer/http/liveregistry.h/.cpp`（内存房间表）
- Modify: `MediaServer/main.cpp`（启动 8081）
- Modify: `MediaServer/handler/videohandler.cpp`（`C2S_LIVE_LIST`）
- Modify: VM 上的 `/usr/local/nginx/conf/nginx.conf`

**Steps:**

- [ ] nginx rtmp 段（改前备份，改后 `nginx -t`）：

```nginx
application live {
    live on;
    hls on;
    hls_path /var/media/hls;
    hls_fragment 3;
    hls_playlist_length 30;

    # 直播存档（导图 2.2「录制归档」）：每路流落一个 flv，供事后回看
    record all;
    record_path /var/media/live;
    record_unique on;

    on_publish      http://127.0.0.1:8081/publish;
    on_publish_done http://127.0.0.1:8081/unpublish;
}
```
  `on_publish` 返回 2xx 才放行，返回 403 会被 nginx 断开推流。
  存档文件形如 `/var/media/live/1_videopro-live-2026-20261115-211003.flv`，本阶段只落盘不做入库；把存档接成"点播回放"见 index 的 Deferred Decisions「直播存档入库」。

- [ ] `authhttp` 实现约束（这是全项目唯一手写 HTTP 的地方，范围要卡死）：
  - 只监听 `127.0.0.1:8081`（不对外，避免暴露）；
  - 只处理 `GET`，请求行格式 `GET /publish?name=<key>&call=publish HTTP/1.0`；
  - 读到 `\r\n\r\n` 就处理，不解析 body，不支持 chunked，不支持 keep-alive；
  - 回包固定 4 行，5 秒未收全就断开：

```cpp
// 合法
"HTTP/1.0 200 OK\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"
// 拒绝
"HTTP/1.0 403 Forbidden\r\nContent-Length: 0\r\nConnection: close\r\n\r\n"
```

- [ ] 鉴权规则（本阶段刻意从简，写清楚边界）：
  - `name` 形如 `<uid>_<key>`，取最后一段与 `config.ini` 的 `[live] publishKey` 比对；
  - 比对通过 → 200，并把 `name` 放进 `LiveRegistry`（`QHash<QString, QDateTime>`）；
  - `/unpublish?name=...` → 从 registry 移除，永远回 200；
  - `call` 不是 `publish`/`done` 的回 200（nginx 的其它回调不拦）。

- [ ] `C2S_LIVE_LIST` 从 registry 读（**不去解析 nginx stat 页**，省一个模块依赖）：

```json
{ "code":0, "items":[
  { "name":"1_abc", "title":"我的直播间", "rtmpUrl":"rtmp://192.168.1.50:1935/live/1_abc",
    "hlsUrl":"http://192.168.1.50/hls/1_abc.m3u8", "startedAt":"2026-11-15 21:10:03" } ] }
```
  registry 条目超过 6 小时未收到 `unpublish` 视为僵尸，查询时过滤掉。

- [ ] 验证：

```bash
# 错误密钥：ffmpeg 推流应被拒
ffmpeg -re -f lavfi -i testsrc=size=640x360:rate=25 -f lavfi -i sine=frequency=440 \
  -c:v libx264 -preset ultrafast -c:a aac -f flv rtmp://192.168.1.50:1935/live/wrongkey
```
  Expected: 几秒内报 `Error opening output ... I/O error` 或 `Server error`，推流中断。

```bash
# 正确密钥
ffmpeg -re -f lavfi -i testsrc=size=640x360:rate=25 -f lavfi -i sine=frequency=440 \
  -c:v libx264 -preset ultrafast -c:a aac -f flv rtmp://192.168.1.50:1935/live/1_videopro-live-2026
curl -s -o /dev/null -w "%{http_code}\n" http://192.168.1.50/hls/1_videopro-live-2026.m3u8
```
  Expected: 推流持续 10 秒不报错；`curl` 返回 200（前几秒可能 404，等切片生成）。

**Security/Boundary Notes:** 8081 必须绑 `127.0.0.1`，且 ufw 不放行该端口。`publishKey` 是共享密钥、不是账号体系，泄露后只能改配置重启；真正的 per-user token 鉴权见 index 的 Deferred Decisions「per-user 推流 token」。

---

## Task 3: 直播工作室入口与直播页列表

**Goal:** 从客户端一键开播，直播页看到房间并拉流。

**Files:**
- Modify: `VideoPro/videomenu.ui`（`page_live` 的 `livecard_*` → `lv_live`）
- Modify: `VideoPro/videomenu.cpp/.h`（`pb_goLive` / `pb_sideLiveStudio` / `lv_live`）
- Modify: `VideoPro/ui/videocarddelegate.h/.cpp`（新增直播角标）

**Steps:**

- [ ] 先备份：`cp videomenu.ui videomenu.ui.bak-phase5`。

- [ ] `page_live` 改法：删 `livecard_1..3`（连 `lb_liveCover*`/`lb_liveTitle*`/`lb_liveTag*`/`lb_liveMeta*`），拖入 `QListView lv_live`，参数与 `lv_home` 一致。

- [ ] delegate 增加直播角标：

```cpp
enum VideoRole { /* ...原有... */ RoleLive = Qt::UserRole + 9 };
```
  `paint()` 在封面右下角画完时长后，若 `RoleLive` 为真，再在**左上角**画一个 44×20 的圆角矩形（`#FB7299`），白字「直播中」11px。时长角标在这一项上不画（直播没有总时长）。

- [ ] `pb_goLive` 与 `pb_sideLiveStudio` 都调同一个函数：

```cpp
void VideoMenu::onStartLiveStudio()
{
    // 按需创建、关闭即销毁，避免两个实例同时抢摄像头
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

        const QString url = ui->le_rtmpUrl->text().trimmed();
        if (!url.isEmpty())
            m_liveWindow->setStreamUrl(url);
    }

    m_liveWindow->show();
    m_liveWindow->raise();
    m_liveWindow->activateWindow();
}
```

- [ ] 直播页进页面时请求 `LIVE_LIST`（挂在现有的 `VideoMenu::applyNav()` 的 `case 1:` 分支里，`showPage(1)` 与侧栏点击都走这条路）：

```cpp
case 1:                                   // applyNav 内
    ui->pb_navLive->setChecked(true);
    ui->pb_sideLive->setChecked(true);
    m_liveModel->clear();
    NetClient::instance()->fetchLiveList();
    break;
```
  回包写入 `m_liveModel`，`RoleLive=true`，`RoleHlsUrl=hlsUrl`。列表为空时显示空态「当前没有人直播，点右上角「开始直播」试试」。

- [ ] 双击直播卡片 → `Dialog::playMedia(hlsUrl, title)`。HLS 有 3–6 秒延迟，属正常，不视为缺陷。

- [ ] 验证：

| 步骤 | 期望 |
| --- | --- |
| 点「开始直播」 | 弹出「VideoPro - 直播工作室」窗口，地址栏已按设置填好 |
| 点「开始」推流 | 标题变「直播中」+计时，状态栏显示「推流中」，nginx 日志有 `publish` 记录 |
| 回客户端直播页刷新 | 出现 1 个「直播中」卡片 |
| 双击卡片 | 播放器播放，延迟 3–6 秒 |
| 推流端点「结束」 | 直播页刷新后卡片消失 |
| 手动改错误 key 推流 | 被 403 拒绝，直播页不出现 |

**Visual Verification:** 截图 `screenshots/phase5_live.png`，对照 `ui-v2/03_live.png`：3 列布局、卡片宽度、页面标题一致，新增的只有「直播中」角标。

---

## Phase Completion Checklist

- [x] recordvideo 全部功能已并入 `VideoPro/live/`，主界面两个入口可打开工作室
- [x] 推流端到端通过（客户端 `--push` → `publish started` → HLS 可拉）
- [x] 错误 key 被 403 拒绝（ffmpeg 报 I/O error），正确 key 能推且 HLS 200
- [x] 8081 只监听 127.0.0.1（`ss -lnt` 显示 `127.0.0.1:8081`）
- [x] 直播页列表来自 `LIVE_LIST`（推流时 1 条，停播后 0 条）
- [ ] 双击直播卡片播放未实测（与点播共用 `playMedia`，链路已验证）
- [ ] 三个 `.ui` 备份文件都在（phase2/4/5），任一阶段可单独回退
- [ ] 可以进入 Phase 6
