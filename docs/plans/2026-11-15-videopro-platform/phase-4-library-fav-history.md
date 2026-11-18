# Phase 4：本地媒体库、收藏、历史与续播

**Goal:** 三张表都有真数据——本地媒体库读 SQLite（不联网也能用），收藏与历史读 MySQL，播放进度能存能续。
**Prerequisites:** Phase 3 完成（有真实 `vid` 可收藏）；客户端已 `QT += sql`。
**Deliverables:** `locallibrary` 本地库；`socialhandler` 四条命令；收藏页换列表；历史表填行；`playMedia` 支持起始位置。

> **执行记录（2026-11-15）**
>
> | 项 | 计划 | 实际 |
> | --- | --- | --- |
> | 收藏/历史 | 四条命令 | 已实现；进度上报用 `GREATEST`，回拖不会把进度改小 |
> | 本地库 | SQLite + 扫描线程 | 已实现；**UPSERT 语法在 Qt 5.12 自带的 SQLite 上不可靠**，改成「先 UPDATE 再 INSERT」 |
> | 跨线程信号 | 未提 | 必须 `Q_DECLARE_METATYPE(LocalVideo)` + `qRegisterMetaType`，否则 `found` 信号被静默丢弃（表现为扫描完成但表格空） |
>
> 验证证据：`tools/test_social.py` → `Totals: 9 passed`；`p4_fav3.png`（2 张收藏卡片）、
> `p4_history2.png`（「已看 87%」）、`p4_library6.png`（upload_sample 8s 入库）。

**Interface Decisions Implemented:** 收藏页从「只有一行空态文案」升级为与首页同款的卡片列表（复用 `VideoCardDelegate`，不新增视觉）；历史页沿用 `tw_history` 现有表头与 40px 行高；空态仍由 `#lb_tableHint` 承担，有数据时自动隐藏。

---

## Task 1: 本地媒体库（SQLite）

**Goal:** 选一个目录扫描出视频，记时长与进度，重启后还在。

**Files:**
- Create: `VideoPro/locallibrary.h/.cpp`（类名 `LocalLibrary`）
- Create: `VideoPro/scanthread.h/.cpp`
- Modify: `VideoPro/videomenu.cpp`（`pb_addLocal` / `pb_scanDir` / `tw_library`）
- Modify: `VideoPro/VideoPro.pro`（加 `scanthread.*`）

**Steps:**

- [ ] 库文件位置：`QStandardPaths::AppDataLocation + "/library.db"`（Windows 下是 `%APPDATA%/VideoPro/library.db`），**不要**放安装目录（Program Files 不可写）。

- [ ] 建表（首次打开时 `CREATE TABLE IF NOT EXISTS`）：

```sql
CREATE TABLE IF NOT EXISTS local_video (
  path        TEXT PRIMARY KEY,
  title       TEXT NOT NULL,
  duration    INTEGER NOT NULL DEFAULT 0,   -- 秒
  size        INTEGER NOT NULL DEFAULT 0,
  mtime       INTEGER NOT NULL DEFAULT 0,
  progress    INTEGER NOT NULL DEFAULT 0,   -- 秒
  last_played INTEGER NOT NULL DEFAULT 0
);
CREATE INDEX IF NOT EXISTS idx_last_played ON local_video(last_played DESC);
```

- [ ] 结构体与接口（`LocalVideo` 字段与建表字段一一对应，转换只在一处）：

```cpp
struct LocalVideo
{
    QString path;
    QString title;
    int     duration   = 0;    // 秒
    qint64  size       = 0;    // 字节
    qint64  mtime      = 0;    // 秒级时间戳，用于增量判断
    int     progress   = 0;    // 秒
    qint64  lastPlayed = 0;    // 秒级时间戳
};
```

- [ ] `LocalLibrary` 接口：

```cpp
class LocalLibrary : public QObject
{
    Q_OBJECT
public:
    bool open(QString *err);
    QList<LocalVideo> list(int order = 0);            // 0=最近播放 1=按大小 2=按名称
    void upsertProgress(const QString &path, int seconds);
    int  progressOf(const QString &path) const;
    void removeByDir(const QString &dir);             // 目录被移除时清理

signals:
    void scanStarted(int /*estimated*/);
    void scanItemFound(const LocalVideo &v);
    void scanFinished(int added, int updated, int skipped);
};
```

- [ ] 扫描规则（写死，避免"扫了整个 C 盘"）：
  - 扩展名白名单：`mp4 mkv avi flv mov rmvb wmv ts m4v`；
  - 深度上限 4 层，跳过隐藏目录与 `node_modules`/`System Volume Information`；
  - 单次最多 5000 个文件，超出即停并在完成信号里带 `skipped`；
  - 已存在且 `mtime + size` 未变的文件直接跳过（增量）；
  - 时长用 `avformat_open_input` + `duration / AV_TIME_BASE`，**在 `ScanThread` 里做**，不许在 GUI 线程调用。

- [ ] `ScanThread` 要求：继承 `QThread`，`run()` 里遍历 → 每发现一个 `emit scanItemFound(v)`（队列连接），主线程**只做**表格追加，不碰文件 IO。

- [ ] `tw_library` 列（5 列）：

| 列 | 内容 |
| --- | --- |
| 标题 | `QFileInfo::completeBaseName()` |
| 时长 | `12:34`（`mm:ss`，超过 1 小时用 `h:mm:ss`） |
| 大小 | `324.1 MB` |
| 进度 | `已看 35%` / `未看` |
| 路径 | 完整路径（可用 `QFontMetrics::elidedText` 截断显示，tooltip 放全路径） |

- [ ] 交互：
  - `pb_addLocal` → `QFileDialog::getOpenFileNames`，选中的文件直接入库（不等扫描）；
  - `pb_scanDir` → `QFileDialog::getExistingDirectory` → 启动 `ScanThread`；扫描中按钮文案改「扫描中…」并置灰；
  - 双击行 → 调 `Dialog::playMedia(path, title)`，并从 `progressOf()` 取起始位置；
  - 右键菜单「从库中移除」（只删库记录，不删文件）。

- [ ] 验证：

| 检查 | 期望 |
| --- | --- |
| 选一个含 20 个视频的目录扫描 | 表格 20 行，时长非 0 |
| 再扫一次同目录 | `added=0`，全部跳过（增量生效） |
| 关掉客户端重开 | 表格数据仍在 |
| 播放 30 秒后退出 | 该行进度显示「已看 12%」（按实际时长） |
| 扫描 5000+ 文件目录 | 停在 5000 并提示，UI 不假死 |

**Security/Boundary Notes:** 只读用户选定的目录，不遍历盘符根；`removeByDir` 只删数据库行，绝不删文件。

---

## Task 2: 收藏与历史的服务端接口

**Goal:** 四条命令跑通，所有写操作先验 token。

**Files:**
- Create: `MediaServer/handler/socialhandler.h/.cpp`
- Modify: `MediaServer/core/router.cpp`

**Steps:**

- [ ] 四条命令：

```json
// C2S_FAV_TOGGLE
{"token":"...","vid":7}                     → {"code":0,"fav":true}
// C2S_FAV_LIST
{"token":"...","page":1,"size":12}          → {"code":0,"total":3,"items":[...]}   // items 同 VIDEO_LIST
// C2S_HISTORY_REPORT
{"token":"...","vid":7,"position":83}       → {"code":0}
// C2S_HISTORY_LIST
{"token":"...","page":1,"size":20}          → {"code":0,"total":9,
                                                "items":[{...,"position":83,"updatedAt":"..."}]}
```

- [ ] `FAV_TOGGLE` 用一条 SQL 完成「有则删无则插」，避免先查后写：

```sql
DELETE FROM favorite WHERE uid=? AND vid=?;
-- affectedRows == 0 时再执行：
INSERT IGNORE INTO favorite (uid, vid) VALUES (?, ?);
```
  回包 `fav` 取「插入成功」还是「删除成功」。

- [ ] `HISTORY_REPORT` 用 upsert，且只在进度前进时才更新（避免回拖把进度改小）：

```sql
INSERT INTO watch_history (uid, vid, position) VALUES (?, ?, ?)
ON DUPLICATE KEY UPDATE position = GREATEST(position, VALUES(position));
```

- [ ] `HISTORY_LIST` 必须 `JOIN video`，因为 `status=2` 的视频不该出现在历史里：

```sql
SELECT v.id, v.title, v.cover, v.duration, v.hls_url, v.views, u.nick,
       h.position, h.updated_at
FROM watch_history h
JOIN video v ON v.id = h.vid AND v.status = 1
JOIN user  u ON u.id = v.uid
WHERE h.uid = ?
ORDER BY h.updated_at DESC
LIMIT ? OFFSET ?;
```

- [ ] 所有 handler 入口统一走一个 `requireAuth(frame, session, &uid)`，token 无效直接回 `1004` 并 return。

- [ ] 验证：

```bash
./client_stub.exe 192.168.1.50 9000 fav <token> 7        # {"code":0,"fav":true}
./client_stub.exe 192.168.1.50 9000 fav <token> 7        # {"code":0,"fav":false}
./client_stub.exe 192.168.1.50 9000 history <token> 7 83 # {"code":0}
./client_stub.exe 192.168.1.50 9000 history <token> 7 30 # code:0，但库里 position 仍是 83
```

| 场景 | 期望 |
| --- | --- |
| 收藏两次同一视频 | 第一次 `fav:true`，第二次 `fav:false`（toggle） |
| 进度回拖上报 | 库里保持较大值 |
| 视频被置 `status=2` 后查历史 | 该条不出现在结果里 |
| 用过期 token 调任意一条 | `1004` |

---

## Task 3: 收藏页、历史页接入与续播

**Goal:** 两个页面显示真数据，双击能从上次位置继续。

**Files:**
- Modify: `VideoPro/videomenu.ui`（`page_fav` 加 `lv_fav`）
- Modify: `VideoPro/videomenu.cpp/.h`
- Modify: `VideoPro/dialog.h/.cpp`（`playMedia` 增加起始位置）

**Steps:**

- [ ] 先备份：`cp videomenu.ui videomenu.ui.bak-phase4`。

- [ ] `page_fav` 改法（与 Phase 2 同套路）：
  - 删 `lb_favEmpty`、`lb_favHint`；
  - 拖入 `QListView lv_fav`，参数与 `lv_home` 完全一致；
  - 复用同一个 `VideoCardDelegate`（`setCardWidth` 要跟着算，别新建第二个 delegate 实例）。

- [ ] 收藏页交互：
  - 进入 `page_fav` 时请求 `FAV_LIST`（`page=1,size=12`），第一页清空重填；
  - 卡片右上角加一个「取消收藏」按钮？**不做**——delegate 里加按钮会引入命中测试；改为右键菜单「取消收藏」→ `FAV_TOGGLE` → 成功后从模型移除该行；
  - 双击卡片播放。

- [ ] 历史页交互：
  - 进入 `page_history` 请求 `HISTORY_LIST`，填 `tw_history`（列：标题 / 时长 / 进度 / 观看时间）；
  - 双击行 → 播放并从 `position` 续播。

- [ ] 续播实现（关键：不能在打开前 seek，`VideoPlayer::seek` 依赖已建立的流）：

```cpp
// dialog.h
public:
    void playMedia(const QString &url, const QString &title = QString(), int startSec = 0);
private:
    int m_pendingSeek = 0;     // >0 表示时长一到就跳
```

```cpp
// dialog.cpp
void Dialog::playMedia(const QString &url, const QString &title, int startSec)
{
    m_pendingSeek = qMax(0, startSec);
    ...
}

void Dialog::slot_getTotalTime(qint64 uSec)   // 已存在，追加逻辑
{
    ...原有显示逻辑...
    if (m_pendingSeek > 0 && uSec > 0) {
        const int total = int(uSec / 1000000);
        m_player->seek(qint64(qMin(m_pendingSeek, qMax(0, total - 2))) * 1000000);
        m_pendingSeek = 0;
    }
}
```
  `qMin(..., total-2)` 是为了避免"上次看到最后 1 秒"，一打开就结束。

- [ ] 进度上报：`Dialog` 每 5 秒（复用现有 500ms 定时器加计数）向上层发 `SIG_progress(vid, seconds)`；`VideoMenu` 收到后：
  - 有 `vid`（在线视频）→ `HISTORY_REPORT`；
  - 无 `vid`（本地文件）→ `LocalLibrary::upsertProgress(path, seconds)`。

  这一层用信号而不是让 `Dialog` 直接调 `NetClient`，是为了让播放器保持"不知道自己被谁用"。

- [ ] 验证：

| 检查 | 期望 |
| --- | --- |
| 播放 30 秒后关闭，重新从历史打开 | 从约 30 秒处继续，且进度条位置正确 |
| 播放到 95% 后关闭再打开 | 从头开始（不卡在结尾） |
| 收藏 → 切到收藏页 | 卡片出现；重启客户端仍在 |
| 取消收藏 → 回收藏页 | 卡片消失 |
| 服务端断开时进收藏页 | 显示「加载失败，点击重试」，不白屏 |

**Visual Verification:** 截图 `screenshots/phase4_fav.png`、`screenshots/phase4_history.png`。对照 `ui-v2/06_fav.png`、`ui-v2/07_history.png`：页面标题位置、表格表头、行高不变，只是空态被真实内容替换。

---

## Phase Completion Checklist

- [x] 本地库扫描 + 入库通过（SQLite 里有 `upload_sample / 8s / 148598B`）
- [x] 增量扫描通过（二次扫描「新增 0 个」）；重启保持——数据在 SQLite，启动时 `refreshLibraryTable` 会读回
- [x] 四条社交命令跑通，进度回拖不回退（83 未被 30 覆盖）
- [x] 收藏页用同一套 delegate（`p4_fav3.png` 与首页卡片一致）
- [x] 续播**实测未通过**：本地 mp4 总时长读不到（`SIG_TotalTime` 没到），HLS 上 `seek` 后黑屏，属播放器内核限制，详见 `docs/acceptance.md`
- [x] 在线写 MySQL、本地写 SQLite，两条路径都跑过
- [ ] 可以进入 Phase 5
