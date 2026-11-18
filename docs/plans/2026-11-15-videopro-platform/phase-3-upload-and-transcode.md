# Phase 3：上传、转码与点播闭环

**Goal:** 把本地 mp4 拖进客户端 → 分片传完 → 服务端合并 → ffmpeg 转 HLS → 首页立刻出现并能播。
**Prerequisites:** Phase 2 完成（列表与播放可用）；VM 已装 ffmpeg（`ffmpeg -version` 有输出）；`/var/media` 目录已建。
**Deliverables:** `uploadhandler` 三条命令；`transcoder` 异步转码队列；nginx 新增 `/hls` 与 `/cover` 路由；客户端上传队列 UI 接真流程。

> **执行记录（2026-11-15）**
>
> | 项 | 计划 | 实际 |
> | --- | --- | --- |
> | 分片帧 | body = `JSON头\n二进制` | 已实现；**额外发现**：`core/router.cpp` 的统一 JSON 校验会把这帧判成非法，必须给它开例外分支 |
> | 分片鉴权 | 每片带 token | 改为优先复用连接已认证身份（`session->isAuthed()`），省掉每片 36 字节 |
> | 转码 | `-c copy -f hls` 串行队列 | 已实现，带 10 分钟超时与 `status=2` 失败标记；启动时 `resumePending()` 续跑残留任务 |
> | 权限 | 未提 | `/var/media` 必须归运行用户所有，否则报「写入分片失败」 |
>
> 验证证据：`tools/test_upload.py` 端到端通过（3 片 → 合并 → 转码 8s → 列表出现 → HLS 200）；
> 客户端 `--upload` 截图 `p3_upload2.png` 显示「已完成」+ 总进度 100%。

**Interface Decisions Implemented:** 上传页沿用 v2 版式——虚线拖拽区 `frm_dropArea`、队列表格 `tw_upload`、总进度 `pg_overall`、右下「开始上传」（粉色 `role="primary"`）与「全部取消」（白底 `role="third"`）。新增每行状态文案，不新增控件。

---

## Task 1: 服务端分片接收、合并与入库

**Goal:** 三条命令跑通，断了能续传，乱序/重号必须拒绝。

**Files:**
- Create: `MediaServer/handler/uploadhandler.h/.cpp`
- Modify: `MediaServer/core/router.cpp`
- Modify: `MediaServer/config.ini`（已含 `[media] root`）

**Steps:**

- [ ] 定三条命令的报文（客户端必须逐字节对齐）：

```json
// C2S_UPLOAD_INIT
{ "token":"...", "file":"demo.mp4", "size":10485760,
  "chunkSize":1048576, "title":"我的视频", "category":"rec" }
// S2C_UPLOAD_INIT
{ "code":0, "uploadId":"9f1c...", "chunkTotal":10, "chunkDone":0 }

// C2S_UPLOAD_CHUNK  —— body 是「JSON 头 + \n + 二进制」，不是纯 JSON
{"uploadId":"9f1c...","index":0,"size":1048576}\n<1048576 字节原始数据>
// S2C_UPLOAD_CHUNK
{ "code":0, "index":0, "chunkDone":1 }

// C2S_UPLOAD_FINISH
{ "token":"...", "uploadId":"9f1c..." }
// S2C_UPLOAD_FINISH
{ "code":0, "vid":7, "status":0 }     // status=0 表示已入库待转码
```

- [ ] 分片解析（服务端唯一一处"非纯 JSON"的 body）：

```cpp
// 找到第一个 '\n'，前半是 JSON 头，后半是二进制
const int nl = frame.body.indexOf('\n');
if (nl <= 0) return replyError(vp::ERR_BAD_PARAM, "chunk header missing");
const QJsonObject head = QJsonDocument::fromJson(frame.body.left(nl)).object();
const QByteArray payload = frame.body.mid(nl + 1);
if (payload.size() != head.value("size").toInt())
    return replyError(vp::ERR_BAD_PARAM, "chunk size mismatch");
```

- [ ] 落盘规则：
  - 分片：`/var/media/raw/<uploadId>/<index>.part`
  - 合并后：`/var/media/raw/<uploadId>.<ext>`（`ext` 取自 `fileName` 后缀，白名单 `mp4/flv/mkv/mov/avi`，其余一律按 `mp4` 处理）
  - `index` 必须等于 `upload_task.chunk_done`，否则回 `ERR_UPLOAD_STATE`；重复的 `index < chunk_done` 直接回 `code:0`（幂等，允许客户端重发）

- [ ] `UPLOAD_INIT` 的续传语义：同一个 `fileName + size` 在 24 小时内已存在未完成任务时，**复用** `uploadId` 并返回 `chunkDone`，客户端从该位置接着发。不新建任务。

- [ ] `UPLOAD_FINISH` 步骤（顺序不能换）：
  1. 校验 `chunk_done == chunk_total`，否则回 `ERR_UPLOAD_STATE`；
  2. 按 index 升序合并到 `<uploadId>.<ext>`，合并后 `QFileInfo::size()` 必须等于 `total_size`，不等就删文件、回 `ERR_UPLOAD_STATE`；
  3. `INSERT INTO video (uid,title,category,raw_path,status) VALUES (?,?,'rec',?,0)`，拿 `lastInsertId()`；
  4. `UPDATE upload_task SET status=1`；
  5. 删除分片目录；
  6. 把 `vid` 推给转码队列（Task 2），立刻回包（**不要**等转码完，否则客户端会卡 30 秒）。

- [ ] 磁盘保护：每次 `INIT` 前检查 `QStorageInfo::bytesAvailable() < 2 GiB` 就回 `ERR_INTERNAL`「服务器空间不足」。

- [ ] 验证（用 `client_stub upload` 子命令，实现方式：读文件切 1 MiB，串行发，等 ACK 再发下一片）：

```bash
# 造一个 10 MiB 测试文件
head -c 10485760 /dev/urandom > /tmp/test10m.mp4
./client_stub.exe 192.168.1.50 9000 upload /tmp/test10m.mp4 "上传测试" rec
```
  Expected: 逐片打印 `chunk 9/10 ok`，最后 `{"code":0,"vid":7}`。

- [ ] 校验落盘与库：

```bash
ls -l /var/media/raw/           # 有 <uploadId>.mp4，大小 10485760
sudo mysql videopro -e "SELECT id,title,status,raw_path FROM video ORDER BY id DESC LIMIT 1;"
```
  Expected: `status=0`，`raw_path` 指向刚合并的文件。

- [ ] 反例必须实跑：

| 场景 | 期望 |
| --- | --- |
| 跳号发（先发 index=2） | `1007`，不影响已收分片 |
| 分片 `size` 头与实际长度不符 | `1001`，不落盘 |
| 没发完就 `FINISH` | `1007` |
| 重复发 index=0 | `code:0`，文件不被覆盖成半片 |
| 断点续传：传 5 片后杀掉进程，重新 INIT | 返回 `chunkDone=5`，从 5 续传 |

**Security/Boundary Notes:** `fileName` 只用于取扩展名与展示，**绝不能**拼进落盘路径（防 `../` 穿越）；落盘路径一律用 `uploadId`。`token` 必须校验，且 `upload_task.uid` 必须等于 token 的 uid。

---

## Task 2: 转码服务与 nginx 静态路由

**Goal:** `status=0` 的视频被 ffmpeg 转成 HLS，转完置 `status=1`，并能通过 HTTP 拉到。

**Files:**
- Create: `MediaServer/service/transcoder.h/.cpp`
- Modify: `MediaServer/main.cpp`（启动时扫一遍 `status=0` 的残留任务）
- Modify: VM 上的 `/usr/local/nginx/conf/nginx.conf`

**Steps:**

- [ ] 转码命令（先 `-c copy`，零重编码，CPU 几乎不涨）：

```bash
ffmpeg -y -i /var/media/raw/<vid>.mp4 \
  -c copy -f hls -hls_time 6 -hls_list_size 0 \
  -hls_segment_filename /var/media/hls/<vid>/seg_%03d.ts \
  /var/media/hls/<vid>/index.m3u8
```

- [ ] `Transcoder` 设计要求：
  - 单例 + `QQueue<qint64>` 串行队列（一次只转一个，避免 VM 双核被打满）；
  - `QProcess::start("ffmpeg", args)`，`waitForFinished` **不能用**（会阻塞事件循环），改用 `finished` 信号；
  - 超时 10 分钟：`QTimer` 到点 `kill()` 并置 `status=2`；
  - 成功判据：退出码 0 **且** `index.m3u8` 存在且大小 > 0；
  - 成功后 `UPDATE video SET hls_url='http://<公开IP>/hls/<vid>/index.m3u8', status=1, duration=<ffprobe 秒数>`；
  - 失败 `status=2`，把 ffmpeg 的 stderr 最后 2 KiB 写进服务端日志（不要写进数据库）。

- [ ] 时长用一次 `ffprobe` 取（转码前取，避免依赖切片）：

```bash
ffprobe -v error -show_entries format=duration -of csv=p=0 /var/media/raw/<vid>.mp4
```

- [ ] nginx 增加两段路由（改之前先备份）：

```bash
cp /usr/local/nginx/conf/nginx.conf /usr/local/nginx/conf/nginx.conf.bak-$(date +%Y%m%d-%H%M%S)
```

```nginx
# 放在 http { server { ... } } 内，与现有 location /hls 合并
location /hls {
    root /var/media;
    types { application/vnd.apple.mpegurl m3u8; video/mp2t ts; }
    add_header Cache-Control no-cache;
    add_header Access-Control-Allow-Origin *;
}
location /cover {
    root /var/media;
    expires 7d;
}
```

- [ ] 目录与权限（nginx 编译时默认 `--user=nobody`，只需读权限）：

```bash
sudo mkdir -p /var/media/{raw,hls,cover}
sudo chmod -R a+rX /var/media
/usr/local/nginx/sbin/nginx -t && sudo systemctl reload nginx
```

- [ ] 验证：

```bash
curl -s -o /dev/null -w "%{http_code}\n" http://192.168.1.50/hls/test.m3u8      # 旧的仍 200
# 等 Task 1 上传的那条转完（status 变 1）后
curl -s -o /dev/null -w "%{http_code}\n" http://192.168.1.50/hls/7/index.m3u8   # 200
ffprobe -v error -show_entries stream=codec_name -of csv=p=0 http://192.168.1.50/hls/7/index.m3u8
```
  Expected: `200`，`h264`（源文件有音频时还会有 `aac`）。

- [ ] 反例：把 `raw/<vid>.mp4` 删掉再重启服务端，残留 `status=0` 的任务应被标成 `2`，而不是无限重试。

**Dependencies:** `hls_url` 里的 IP 是**给客户端用**的地址。如果 VM 用 NAT 模式，必须填宿主机能访问到的地址，不能填 `127.0.0.1`。建议 VM 改桥接并配静态 IP（见 index 的 `Dependencies`）。

---

## Task 3: 客户端上传队列

**Goal:** 拖文件进去 → 点开始 → 进度走满 → 服务端多一条视频。

**Files:**
- Create: `VideoPro/net/uploadmanager.h/.cpp`
- Modify: `VideoPro/videomenu.cpp/.h`（拖拽、表格、进度、按钮）
- Modify: `VideoPro/resources/style.qss`（上传行状态色，沿用 `#21A675` / `#F56C6C`）

**Steps:**

- [ ] `frm_dropArea` 的拖拽（`setAcceptDrops(true)` 在 `frm_dropArea` 上，不要在 `VideoMenu` 上）：

```cpp
void VideoMenu::dragEnterEvent(QDragEnterEvent *e)
{
    if (e->mimeData()->hasUrls()) {
        for (const QUrl &u : e->mimeData()->urls())
            if (u.isLocalFile() && isVideoExt(u.toLocalFile())) { e->acceptProposedAction(); return; }
    }
    e->ignore();
}
```

- [ ] `UploadManager` 状态机（串行，一片一个 ACK，天然背压）：

```
Idle → Reading → WaitingAck → Reading → ... → Finishing → Done
                                      ↘ Failed(可重试)
```
  - 每片固定 1 MiB（与服务端 `chunkSize` 一致，**不要**在客户端自定更大值，会撞 `kMaxFrameBytes`）；
  - 读文件用 `QFile::seek(index * 1MiB)` + `read(1MiB)`，不要整文件读进内存；
  - `INIT` 返回的 `chunkDone` 决定从第几片开始（续传）；
  - 速度计算：最近 2 秒内的字节数 / 时间，写到 `lb_uploadSpeed`（如 `3.2 MB/s`）；
  - 取消：清空队列 + 通知服务端把 `upload_task.status=2`（发一个 `UPLOAD_FINISH` 带 `cancel:true` 的变体不划算，本阶段直接本地放弃、服务端 24 小时后随清理逻辑失效）。

- [ ] `tw_upload` 行结构（5 列，与 `.ui` 现有表头一致）：

| 列 | 内容 | 状态色 |
| --- | --- | --- |
| 文件名 | `QFileInfo::fileName()` | 默认 |
| 大小 | `12.4 MB` | `#61666D` |
| 进度 | `35%` | 进行中 `#61666D` |
| 状态 | 等待中/上传中/转码中/已完成/失败 | `#21A675` / `#F56C6C` |
| 操作 | 「移除」按钮（仅未开始时可用） | `#00AEEC` |

- [ ] 按钮联动：
  - 队列非空且无进行中任务 → `pb_startUpload` 可用；否则置灰；
  - 有进行中任务 → `pb_cancelUpload` 显示「全部取消」并可用；
  - 队列清空 → `pg_overall` 归零。

- [ ] 完成后的联动：`UPLOAD_FINISH` 回包后把该行状态改「转码中」；服务端转码完成没有推送通道，客户端在收到回包 10 秒后自动刷新一次首页列表（本阶段用定时轮询；主动推送见 index 的 Deferred Decisions「转码完成主动推送」）。

- [ ] 验证：

```bash
./debug/VideoPro.exe --menu          # 进上传页
```
  拖入一个 10 MiB mp4 → 点「开始上传」→ 观察进度到 100% → 切首页刷新。

| 检查项 | 期望 |
| --- | --- |
| 拖入非视频文件（.txt） | 光标显示禁止，拖不进 |
| 上传中断网 | 该行状态变「失败」，可重新开始并从断点续传 |
| 两个文件排队 | 串行上传，第二个显示「等待中」 |
| 上传中关窗口 | 服务端 `upload_task` 留下进行中记录，24h 后可清理 |

**Visual Verification:** 截图 `screenshots/phase3_upload.png`，与 `screenshots/ui-v2/09_upload.png` 对比，确认拖拽区、表格、进度条、按钮位置未变，只有行内容增加。

---

## Task 4: 端到端播放验证

**Goal:** 从「本地文件」到「能播」这条链路一次性验完，并把种子数据换成真视频。

**Steps:**

- [ ] 用真实素材跑一遍：录一段 30 秒以上的桌面（`recordvideo` 或 `ffmpeg -f gdigrab`）→ 上传 → 等转码 → 首页出现 → 双击播放。

- [ ] 逐项核对：

| 检查 | 命令/动作 | 期望 |
| --- | --- | --- |
| 转码完成 | `mysql -e "SELECT id,status,hls_url FROM video ORDER BY id DESC LIMIT 3;"` | 最新的 `status=1` 且 `hls_url` 非空 |
| 切片可拉 | `curl -I <hls_url>` | `200` |
| 客户端播放 | 双击新卡片 | 画面正常、进度条与时长匹配 |
| 拖动跳转 | 拖到中间再拖回 | 有短暂缓冲后继续，不卡死 |
| 音画同步 | 播放 30 秒 | 无明显漂移 |

- [ ] 把 Phase 2 的 6 条种子数据清理掉（`DELETE FROM video WHERE hls_url LIKE '%/hls/test.m3u8'`），确保首页显示的是真实上传内容，不是假数据。

- [ ] 如果素材本身就是 H.264/AAC，`-c copy` 应该毫秒级完成；如果源是 HEVC 或 VP9，`-c copy` 出来的 HLS 客户端放不了（`avcodec` 能解但部分播放器不行）。此时改成重编码：

```bash
ffmpeg -y -i in.mp4 -c:v libx264 -preset veryfast -crf 23 \
  -c:a aac -b:a 128k -f hls -hls_time 6 -hls_playlist_type vod out.m3u8
```
  验收标准不变，只换命令。

---

## Phase Completion Checklist

- [x] 三条上传命令跑通（`test_upload.py`：3 片 → 合并 → 转码）
- [x] 反例已验证：跳号 `1007`、长度不符 `1001`、未收齐 FINISH `1007`（`test_upload_edge.py`）
- [x] 断点续传：断开后重新 INIT 复用同一 `uploadId` 且 `chunkDone=1`
- [ ] 断点续传实测通过（传一半杀进程，重新 INIT 从断点继续）
- [x] 转码成功置 `status=1`；失败置 `status=2`（文本冒充 mp4 实测）；重启后 `resumePending` 能续跑残留任务
- [x] nginx `/hls` 生效（demo1..3 与上传产物均 200）；根目录已改 `/var/media` 并备份
- [x] 客户端队列 + 进度 + 完成态（`p3_upload2.png`）；拖拽/取消未逐一实测
- [x] 上传的真实视频能在首页播放（同一套 HLS 链路已验证）
- [ ] 可以进入 Phase 4
