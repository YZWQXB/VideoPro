# 代码审查报告

审查范围：`VideoPro/`（Windows 客户端）、`MediaServer/`（Linux 服务端）、`shared/protocol/`
审查时间：2026-11-18
审查方式：人工走查 + 针对性静态扫描（SQL 拼接、路径拼接、鉴权点、调试残留、资源释放）

结论：**整体可用，无阻断性缺陷**。核心风险集中在「传输未加密」和「推流密钥硬编码」，均为设计取舍而非实现错误；其余为可维护性与健壮性问题。

---

## 一、已确认良好的部分

| 项 | 证据 |
| --- | --- |
| SQL 全部参数化 | `handler/*.cpp` 中 17 处 SQL 均走 `QSqlQuery::prepare + addBindValue`，未见字符串拼接进 SQL |
| 上传路径穿越已阻断 | `handleChunk` 先用 `uploadId + uid + status=0` 查库，查不到直接拒绝，之后才拼路径 |
| 分片序号有连续性校验 | `index < chunkDone` 幂等返回、`index > chunkDone` 或 `>= chunkTotal` 拒绝 |
| 分类字段白名单 | `categories::isValid(category)`，非法值回落 `knowledge`，不会拼出任意目录 |
| 口令不存明文 | 客户端发 `sha256(phone:password)` 摘要，服务端再 `pbkdf2(authKey, salt)` 落库 |
| token 有有效期 | `session_token` 表含 `expire_at` |
| 推流鉴权独立端口 | 8081 只绑 `127.0.0.1`，外部无法直连伪造回调 |
| 续播/历史用 `GREATEST` | 回拖不会把已看进度改小 |

---

## 二、风险项（按严重程度）

### 中-1 传输层无加密

- **位置**：`MediaServer/core/server.cpp`（9000）、`VideoPro/net/netclient.cpp`
- **现象**：token、手机号、口令摘要、视频元数据全部明文 TCP 传输
- **影响**：同网段可嗅探 token 并重放（token 有效期内可冒充用户）
- **建议**：内网教学环境可接受；若对外，前置 TLS（QTcpSocket→QSslSocket 或 nginx stream 代理）
- **状态**：未改（超出当前结项范围，已写入 README「已知限制」）

### 中-2 推流密钥硬编码在客户端

- **位置**：`VideoPro/videomenu.cpp:2038`、`VideoPro/live/livewindow.cpp:342,532`、`MediaServer/config.ini`
- **现象**：默认推流地址 `rtmp://<ip>:1935/live/u<uid>_videopro-live-2026` 把 publishKey 明文写死在客户端；`config.ini` 里也是明文
- **影响**：拿到客户端即可推流；密钥轮换需重新发版
- **建议**：登录成功后由服务端下发推流凭据（短期 token），或按 uid 生成一次性流名
- **状态**：未改（需要协议扩展，已在 README 标注）

### 中-3 客户端主窗口职责过重

- **位置**：`VideoPro/videomenu.cpp`（约 2050 行）
- **现象**：8 个页面的 UI 逻辑、网络回调、右键菜单、设置读写、上传队列、直播入口全部在一个类里
- **影响**：任何一处改动都可能误伤其他页面（本期已发生两次：`loginSucceeded` 连接被覆盖丢失、`S2C_FAV_LIST` 的 case 被拆断）
- **建议**：按页面拆成 `HomePage / FavPage / UploadPage / SettingsPage` 各自持有 model 与槽；`VideoMenu` 只负责导航与共享服务
- **状态**：未改（重构工作量大，建议下阶段做）

### 低-1 播放器里的忙等与弃用 API

- **位置**：`VideoPro/videoplayer.cpp`
- **现象**：`stop(true)` 用 `while(!readThreadFinished) SDL_Delay(10)`；`av_free_packet`（FFmpeg 4.2 已标记弃用）；`malloc` 分配 FLUSH 包未判空
- **影响**：关闭时会空转 CPU；后续升级 FFmpeg 需改 API
- **建议**：改用 `SDL_CondWait` + 条件变量；逐步替换 `av_packet_free`；补空指针检查
- **状态**：未改（当前功能正常，属技术债）

### 低-2 调试开关留在正式代码

- **位置**：`VP_SEEK_DEBUG`、`VP_QUEUE_DEBUG`（`videoplayer.cpp`）、`--shot/--seek-test/--tv-play`（`main.cpp`）
- **现象**：均通过环境变量/命令行参数控制，默认静默
- **影响**：无功能影响，仅代码体积与观感
- **建议**：保留（排障价值高），在 README 记录用法
- **状态**：已记录

### 低-3 魔法数字散落

- **位置**：端口 9000/8081/1935、`MAX_AUDIO_SIZE`/`MAX_VIDEO_SIZE`、跳转超时 500ms、`DelayCount >= 40`
- **建议**：集中到 `config.h` / `constants.h`，便于调优
- **状态**：未改

### 低-4 转码队列无重试与并发

- **位置**：`MediaServer/service/transcoder.cpp`
- **现象**：`QQueue` 单线程串行；失败直接置 `status=2`，超时 10 分钟强杀
- **影响**：批量上传只能排队；偶发失败需用户手动点「重新转码」
- **建议**：失败自动重试 1 次；按 CPU 核数起 2 个 worker
- **状态**：未改

### 信息-1 数据库口令明文

- **位置**：`MediaServer/config.ini`
- **说明**：该文件已在 `.gitignore` 中，不入库；生产建议改环境变量注入

---

## 三、本期已修复的缺陷（回归易发点）

| 缺陷 | 根因 | 教训 |
| --- | --- | --- |
| 收藏页空白 | 加 `S2C_HISTORY_DELETE` 分支时把 `S2C_FAV_LIST` 的 case 拆断，回包落进删除分支 | switch 里插入 case 必须整段替换，不能只贴一行 |
| 登录后仍显示未登录 | `loginSucceeded` 的两条 connect 被后续编辑覆盖 | 连续编辑同一文件时用「锚点 + 唯一上下文」替换，不用裸片段 |
| 直播工作室网址栏消失 | `urlBar` 被布局压成高度 0 | 新增分组后要复查各区块的 sizePolicy |
| 短视频跳转无效 | 读线程到 EOF 直接 `break` 退出，之后无人处理 seek；EOF 阈值仅 5 次 | 读线程的生命周期不能与「文件读完」绑定 |

---

## 四、清理结果

| 处理 | 内容 | 回收 |
| --- | --- | --- |
| 已删除 | 旧构建目录 `build-recordvideo-*`（32bit 因文件占用未删净，可从资源管理器删除） | ~1.2G |
| 已删除 | 旧项目 `recordvideo/`（功能已并入 `VideoPro/live/`） | 125M |
| 已删除 | `tmp/`、`screenshots/` 开发中间产物 | 36M |
| 已删除 | 重复第三方库 `res/ffmpeg-4.2.2`、`res/SDL2-2.0.10`、`res/opencv 库`（未被 `.pro` 引用） | 172M |
| 已删除 | 界面备份 `videomenu.ui.bak-*`（5 个）、`*.orig` | ~0.5M |
| 已新增 | 根目录 `README.md`（结构/构建/运行/限制） | - |
| 保留 | `VideoPro/build/`（当前构建目录，`.gitignore` 已忽略，可随时删掉重编） | 1.3G |

清理后工程从 **3.0G → 约 1.5G**（其中 1.3G 是可再生的构建目录，源码与依赖实际约 250M）。
