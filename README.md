# VideoPro / MediaServer

一个自建的「视频点播 + 直播」完整链路：Windows 桌面客户端（Qt Widgets）+ Linux 服务器（Qt Core + MySQL + nginx-rtmp）。

- 客户端：浏览/搜索/收藏/观看历史、上传（分片续传）、内置播放器、电视频道、直播推流工作室
- 服务端：账号体系、视频元数据、HLS 转码队列、上传会话、直播房间注册与状态推送（WebSocket）、nginx 静态分发

> 当前版本：**v1.1**（2026-12-26）· 版本记录见 [§十](#十版本记录) · 客户端稳定性修复见 [§九](#九客户端稳定性修复2026-12-26)

---

## 一、目录结构

```
MediaPro/
├── VideoPro/                 # Windows 客户端（Qt 5.12.11 / MinGW 32bit）
│   ├── VideoPro.pro          # qmake 工程（路径全部用 $$PWD，可整目录搬走）
│   ├── videomenu.*           # 主窗口：首页/直播/电视/收藏/历史/媒体库/上传/设置
│   ├── dialog.*              # 播放器窗口（播放、跳转、全屏、倍速样式位）
│   ├── videoplayer.*         # 解码播放核心（FFmpeg + SDL2）
│   ├── live/                 # 直播工作室（采集、推流、录像）
│   ├── net/                  # 协议编解码、网络客户端
│   ├── ui/                   # 卡片委托、缩略图加载、自定义控件
│   ├── ffmpeg-4.2.2/         # FFmpeg 头文件与 lib（随工程，约 55MB）
│   └── SDL2-2.0.10/          # SDL2 头文件与 lib
├── MediaServer/              # Linux 服务端（Qt 5.15 / MySQL）
│   ├── build.sh              # 命令行构建（输出 ./videopro）
│   ├── videopro.pro
│   ├── handler/              # 各命令处理器：auth / video / upload / social
│   ├── service/              # 业务服务：转码队列等
│   ├── http/                 # 直播推流鉴权（127.0.0.1:8081）
│   ├── core/                 # 会话、路由、监听
│   └── deploy/               # nginx.conf、systemd unit、部署脚本
├── shared/protocol/          # 客户端/服务端共用的协议定义（帧格式 + 命令号）
├── res/opencv/               # OpenCV（直播采集用；体积大，未入库，需自行放置）
├── tools/                    # 接口自测 + 压测脚本（Python，直接走 TCP 协议）
├── tests/                    # 独立的最小验证程序
└── docs/                     # 设计、协议、部署、测试报告
```

## 二、环境要求

| 端 | 依赖 |
| --- | --- |
| 客户端 | Qt 5.12.11 (MinGW 7.3 32bit)、FFmpeg 4.2.2（工程内自带）、SDL2 2.0.10（工程内自带）、OpenCV（`res/opencv`） |
| 服务端 | Ubuntu 22.04、Qt 5.15（`qtbase5-dev` + `libqt5websockets5-dev`）、g++、MySQL 8、nginx（含 nginx-rtmp-module）、ffmpeg、**stunnel4**（RTMPS 终止） |
| 协议 | 自定义二进制（4 字节长度 + 2 字节命令号 + JSON/原始载荷），见 `docs/protocol.md` |

## 三、构建与运行

### 客户端（Windows）

```bash
cd VideoPro
qmake VideoPro.pro
mingw32-make -j4
```

- 产物在 `VideoPro/build/.../debug/VideoPro.exe`
- 首次运行进「设置」填服务器 IP/端口，或直接用默认值
- 调试入口：`--shot <png> <page>`、`--play <url> <png> [起始秒]`、`--seek-test <url> "5,30,60"`、`--shot-live <png>`、`--play-cycle <url> <轮数> <间隔ms> [起始秒]`（高频开关播放窗回归）、`--play-multi <url> <窗数> <秒>`（多窗口并发播放）、`--preview-abort <url> <delayMs> <轮数>`、`--preview-cycle <张数> <间隔ms>`（悬停预览回归）

### 服务端（Linux）

```bash
cd MediaServer
./build.sh                 # 生成 ./videopro
sudo systemctl start mediaserver   # 或直接 ./videopro 前台跑
```

- 配置：`MediaServer/config.ini`（数据库口令、`live/publishKey` 等，**不入库**）
- 端口：`9000` 业务协议、`8081` 直播推流鉴权（只监听 127.0.0.1）
- 部署细节见 `docs/deploy.md`

### 媒体目录约定（服务端）

```
/var/media/
├── categories/<分类>/<vid>.mp4     # 源文件（下载用）
├── hls/<分类>/<vid>/index.m3u8     # 点播切片
├── livehls/<流名>.m3u8             # 直播切片（nginx-rtmp 产出）
├── cover/<vid>.jpg                 # 封面
├── live/                           # 直播录像
└── raw/<uploadId>/                 # 上传分片临时目录
```

## 四、测试

```bash
cd tools
python test_auth.py          # 注册/登录/口令校验
python test_upload.py        # 分片上传 + 转码 + 播放链路
python test_social.py        # 收藏 / 观看历史
python test_recommend.py     # 推荐分页
python test_failure_visibility.py   # 转码失败可见性与重试
```

服务端需先启动；脚本内默认连 `192.168.81.130:9000`，可用环境变量覆盖。

压测工具（见 §六）：
```bash
python3 tools/seed_bench_data.py          # 造 1 万用户/1 万视频/10 万历史基准数据（--clean 清理）
python3 tools/loadtest.py --case live --conns 128 --duration 60          # API 长连接并发
python3 tools/loadtest.py --case live --conns 256 --rate 2000 --duration 60  # API 定速 QPS
python3 tools/hlsbench.py --url https://<host>/hls/<cat>/<vid>/index.m3u8 --conns 256
```

## 五、运维

### 录制文件清理

直播录像落在 `/var/media/live`（nginx-rtmp `record all`），按保留期自动清理。

> ⚠️ 部署时**目录属主必须是 nginx worker 用户**，否则录像静默失败
> （`error.log` 里是 `record: failed to open file ... (13: Permission denied)`）：
>
> ```bash
> sudo chown nobody:xiaobai /var/media/live && sudo chmod 775 /var/media/live
> ```
> 服务端以 `xiaobai` 运行、属于 `xiaobai` 组，所以 775 + 该属主既能让 nginx 写，
> 也能让清理任务删。


```ini
[record]
path=/var/media/live
keepDays=7          # 保留天数
cleanEveryHours=1   # 扫描频率
```

服务端每小时自动扫一次，也可手动执行：

```bash
./videopro --cleanup-records            # 真删
./videopro --cleanup-records --dry-run  # 只看会删哪些
```

### TLS

- HTTPS：nginx 443，自签证书在 `/usr/local/nginx/conf/vp.crt|vp.key`
- RTMPS：`stunnel4` 监听 1936 做 TLS 终止，转发到本机 1935（本机 nginx-rtmp 编译时未带 SSL）

## 六、性能与压测数据

> 测试日期 2026-12-14 · 被测版本 `af1e631`（+ `57cc728`）· 完整报告见 [`docs/perf-report-2026-12-14.md`](docs/perf-report-2026-12-14.md)，原始数据在 `docs/perf-data/2026-12-14/`。
> **结论先行：当前版本 API 能力边界约 120 QPS（列表类），HLS 拉流约 6200 QPS；"2000 QPS" 在 API 侧未达标，差约 16 倍。**
>
> **压测造数已清理（2026-12-17）**：只删 `bench_` 前缀视频及其收藏/历史，原有 21 个视频零改动；脚本 `tools/cleanup_bench_videos.sql`。
>
> **2026-12-25 已上线 Redis 读缓存（Phase 1）**：点播列表 105 → **~1800–2100 QPS**，直播列表 123 → **~6900 QPS**，详情 550 → **~1490 QPS**；定速 2000 QPS 达成（2001.7 / 0 错误）。详见 §6.7。
>
> **2026-12-25 同日完成 Phase 2/3/4**：游标分页（深页 18.5ms → 4.3ms）、标题全文索引（关键字协议层 p50 77ms → ~45ms）、上传/登录写库卸载到线程池（上传 256MB 期间列表 p95 5.9ms；登录 16 并发 106 RPS 且不阻塞列表）、登录失败限流。详见 §6.8。

### 6.1 测试环境与口径

| 项 | 值 |
| --- | --- |
| 服务端 | 4 vCPU / 3.8 GB 虚机，MySQL 8.0.46（`innodb_buffer_pool_size=128MB`），Qt 5.15 单线程事件循环，单 MySQL 连接 |
| 压测端 | Windows 主机，与服务端分机；Python asyncio |
| 数据量级 | **10,026 用户 / 10,021 视频 / 100,018 观看历史 / 50,010 收藏**（`bench_` 前缀，`tools/seed_bench_data.py` 可复现/清理） |
| 每档时长 | 60 秒，**预热 3 秒不计入统计** |
| CPU 口径 | `/proc/<pid>/stat` 每秒采样，**100% = 占满 1 个核**（4 核机器理论 400%） |
| 并发口径 | 长连接 = 一条 TCP 连接内请求-响应串行；定速 = 256 条连接按目标 QPS 均摊发压 |

### 6.2 API 压测（TCP 9000，自定义二进制协议）

**长连接并发：并发涨 32 倍，吞吐不动**

| 接口 | 并发 | RPS | P50 | P95 | P99 | 错误率 | CPU |
| --- | --- | --- | --- | --- | --- | --- | --- |
| 直播列表 `0x0050` | 16 | 102.3 | 141ms | 269ms | 330ms | 0% | — |
| | 64 | 118.0 | 490ms | 955ms | 1149ms | 0% | — |
| | 128 | **123.2** | 936ms | 1869ms | 2425ms | 0% | 65% |
| | 256 | 120.0 | 1924ms | 3943ms | 5421ms | 0% | — |
| | 512 | 113.0 | 3721ms | 7563ms | 8938ms | **1.52%** | — |
| 点播列表 `0x0010` | 16 | 98.8 | 148ms | 253ms | 273ms | 0% | — |
| | 64 | 98.7 | 580ms | 1159ms | 1390ms | 0% | — |
| | 128 | **104.6** | 1108ms | 2178ms | 2823ms | 0% | **29%** |
| | 256 | 102.1 | 2234ms | 4596ms | 6122ms | 0% | — |
| 点播详情 `0x0011` | 64 | 510.1 | 113ms | 224ms | 265ms | 0% | — |
| | 128 | **550.1** | 208ms | 410ms | 529ms | 0% | 43% |

**定速（每秒请求，256 连接）：目标越高，达成率越低，但 0 错误（请求在排队，不是被拒）**

| 目标 QPS | 接口 | 实际 RPS | 达成率 | P50 |
| --- | --- | --- | --- | --- |
| 200 | 点播列表 | 103.8 | 52% | 2.2s |
| 500 | 点播列表 | 106.1 | 21% | 2.2s |
| 1000 | 点播列表 | 102.2 | 10% | 2.3s |
| 1000 | 直播列表 | 125.2 | 13% | 1.8s |
| 2000 | 直播列表 | 124.0 | **6%** | 1.8s |
| 4000 | 直播列表 | 121.2 | 3% | 1.9s |

### 6.3 HLS 拉流（nginx + TLS，keep-alive 复用）

| 场景 | 并发 | RPS | P50 | P95 | P99 | 错误 |
| --- | --- | --- | --- | --- | --- | --- |
| 点播 m3u8 | 64 | 6193 | 9.0ms | 15.3ms | 22.5ms | 0% |
| | 128 | 6258 | 16.1ms | 28.8ms | 48.3ms | 0% |
| | 256 | **6672** | 29.7ms | 56.9ms | 115.0ms | 0% |
| 直播 m3u8 | 64 | 6026 | 8.8ms | 16.3ms | 22.3ms | 0% |
| | 128 | 5698 | 16.9ms | 30.0ms | 58.4ms | 0% |
| | 256 | **6265** | 32.1ms | 60.0ms | 136.7ms | 0% |
| 点播 m3u8+分片 | 8 | 32.1（含分片） | 497ms | — | 586ms | 0% |

- 播放列表拉取 **~6200 QPS**，**已超 2000 目标**，0 错误；瓶颈不在 nginx/Qt。
- 分片为 12.5MB 大文件：8 并发即 **1.6 Gbps**，拉流容量由带宽决定。
- nginx 每连接 100 请求后主动断开（`keepalive_requests` 默认值），真实客户端会重连。

### 6.4 单请求成本与瓶颈证据（本机回环，排除网络）

| 项 | 耗时 | 说明 |
| --- | --- | --- |
| 点播详情 | 2.2ms | 单行查询 |
| 直播列表 | 9.3ms | 内存房间表 + user 表 |
| 点播列表（size=12） | 10.8ms | 见下 |
| 点播列表（size=1） | 8.4ms | **固定成本 8ms，与条数无关** |
| 点播列表（关键字） | 77.1ms | `LIKE '%kw%'` 全表扫描 |
| 点播列表（page=100） | 54.6ms | 深分页 `OFFSET 1188` |

列表 8ms 固定成本的拆解（服务端 profiling 40 次取样）：

| SQL | 平均耗时 |
| --- | --- |
| `SELECT COUNT(*) FROM video WHERE status=1` | **5.51ms**（`EXPLAIN ANALYZE`：覆盖索引扫描 **10021 行**，每页都扫一遍） |
| `SELECT ... JOIN user ... LIMIT 12` | 1.36ms |
| 同上 `OFFSET 1188` | **40.44ms** |

**定性**：点播列表 128 并发时 CPU 仅 29% —— 不是"算不动"，而是**在唯一的 MySQL 连接上排队**；`COUNT(*)` 随数据量线性增长。单线程事件循环 + 单 DB 连接 + 每页一次全索引扫描，三者叠加把 API 压到 ~120 QPS。

### 6.5 优化方向（按收益/成本排序；#1/#5 已由 6.7 的 Redis 缓存覆盖，#2/#3/#4 待做）

| # | 改造 | 预期收益 |
| --- | --- | --- |
| 1 | 列表总数缓存 / 用 `hasMore` 替代 `COUNT(*)` | 列表成本减半，吞吐约 **2×** |
| 2 | 深分页改 keyset（游标） | 40ms → ~1ms |
| 3 | DB 连接池 / 多线程 worker | 解除串行排队，**3–4×**（4 核） |
| 4 | 关键字搜索索引化 | 77ms → 个位数 |
| 5 | 列表结果内存缓存 | 命中后可达数千 QPS |

**算术**：做完 1+2，单线程上限约 280 QPS；加 3（4 核并行）约 1100 QPS；要稳定 2000 QPS 还需 5（缓存命中）。

### 6.6 复现

```bash
python3 tools/seed_bench_data.py          # 造数（--clean 清理）
python3 tools/loadtest.py --host 192.168.81.130 --case live --conns 128 --duration 60 --warmup 3
python3 tools/loadtest.py --host 192.168.81.130 --case live --conns 256 --rate 2000 --duration 60
python3 tools/hlsbench.py --url https://192.168.81.130/hls/game/66/index.m3u8 --conns 256 --duration 25
bash tools/run_matrix.sh <server_pid> docs/perf-data/2026-12-14   # 整组矩阵 + CPU/RSS/fd 采样
```

> ⚠️ 压测前请关闭 Ubuntu 自动升级（`systemctl stop unattended-upgrades apt-daily.timer apt-daily-upgrade.timer`），本次测试期间曾因自动升级重启 MySQL 导致一组数据作废。

### 6.7 Redis 读缓存（2026-12-25，Phase 1 已上线）

> 方案：`docs/plans/2026-12-25-redis-cache-and-concurrency-plan.md` · 原始数据：`docs/perf-data/2026-12-25/`
> 部署：同虚机 `redis-server 6.0.16`（仅 127.0.0.1、`maxmemory 256mb`、`allkeys-lru`、不持久化），服务端经 `libhiredis` 同步访问（连接 100ms / 读写 150ms 超时，连续失败熔断后直接走 DB 降级）。缓存层 `MediaServer/service/cache.{h,cpp}`，测试 `tools/test_cache.py`。

**结果对比（同机、同造数量级：10,028 用户 / 10,021 视频 / 100,018 历史 / 50,010 收藏；60s/档、预热 3s）**

| 接口 | 场景 | 12-14 基线 | Redis 缓存后 | 变化 |
| --- | --- | --- | --- | --- |
| 点播列表 `0x0010` | 长连接 16 | 98.8 RPS / P50 148ms | **1811 RPS** / P50 8.0ms / P99 17.8ms | 18× |
| | 长连接 64 | 98.7 RPS | **1965 RPS** / P50 28.8ms / P99 78ms | 20× |
| | 长连接 128 | 104.6 RPS / P50 1108ms | **1828 RPS** / P50 62ms / P99 179ms | 17× |
| | 长连接 256 | 102.1 RPS | **2151 RPS** / P99 293ms | 21× |
| 直播列表 `0x0050` | 长连接 128 | 123.2 RPS / P50 936ms / P99 2425ms | **6930 RPS** / P50 16.2ms / P99 46.1ms | 56× |
| 点播详情 `0x0011` | 长连接 128 | 550.1 RPS / P50 208ms | **1489 RPS** / P50 77ms / P99 218ms | 2.7× |
| 点播列表（定速） | 目标 1000，64 连接 | 102.2 RPS（10%） | **1000.3 RPS（100%）** / P95 24.6ms / P99 30.2ms | 达标 |
| 点播列表（定速） | 目标 2000，256 连接 | —（12-14 直播 2000 目标仅 6%） | **2001.7 RPS（100%）** / P95 197ms / P99 262ms | 达标 |
| 点播详情（定速） | 目标 1000，64 连接 | — | **999.7 RPS** / P95 42ms / P99 47ms | 达标 |

- Redis 命中率：`keyspace_hits 901,995 / (hits+misses 1,051,115)` ≈ **85.8%**，`used_memory 0.87MB`，`evicted_keys 0`。
- 吞吐上限：点播列表 CPU 约 60–70%（单线程序列化 + Redis 往返已接近上限）；直播列表在消除"每请求解析 config.ini"后 CPU 从 98% 降下来、QPS 再提 32%。
- 仍为单线程事件循环：缓存只能让单请求更便宜，无法突破单核；更高并发需 Phase 3（DB worker 池）。

**改了什么**

| 功能 | 做法 |
| --- | --- |
| 点播列表 | `page≤3` 且无关键字：整页响应缓存 15s±20% 抖动；总数独立缓存 30s（免 `COUNT(*)`）；关键字/深页不缓存整页 |
| 详情 | 响应缓存 30s；响应里的 `views` 用 Redis 实时计数覆盖，不显示旧值 |
| 推荐 | 候选 id 池缓存 60s，服务端内存随机抽 + 应用 `exclude`（全被排除时退到不排除，与原语义一致） |
| 观看数 | 去重 `SET vp:vd:{uid}:{vid} NX EX 300`（顺带修掉原静态 QHash 只增不删的泄漏）；`INCR` 总值与待回写增量；每 60s 用 Lua 原子取增量批量 `UPDATE views = views + n`，失败放回重试 |
| 鉴权 | 登录写 `vp:token:{token}`（TTL 对齐 `expire_at`），`requireAuth` 先查缓存，登出删键 → 立即失效 |
| 直播列表 | 原来每请求 `SELECT id, nick FROM user` **全表**（空广场也扫 1 万行）→ 改为只查在播主播 `WHERE id IN (...)` |
| 配置解析 | 直播列表/社交列表的 `publicBase`、`mediaRoot()` 改走进程内缓存，消除每请求解析 `config.ini` |
| 写路径失效 | 上传完成 / 转码完成或失败 / 编辑 / 删除 / 重试 → 失效详情+列表+总数+推荐池 |

**降级验证**：停掉 Redis 后全接口（登录/列表×10/详情/推荐/直播/观看上报）**错误数 0**，列表均值 5.0ms（走 DB）；重启 Redis 后自动恢复并重建缓存（日志 `[cache] Redis 恢复`）。`[cache] enabled=0` 可一键整体旁路。


### 6.8 Phase 2/3/4：游标分页、全文索引、上传/登录卸载、限流（2026-12-25）

> 原始数据：`docs/perf-data/2026-12-25/`（`api.json`、`login_16conns.json`、`upload_stress.txt`）
> 回归：服务端 **9 套测试全过**（原有 6 套 + `test_cache.py` / `test_phase2.py` / `test_upload.py`）；压测后造数已清理，原有 21 个视频清理前后逐字段一致。

**① 深分页：cursor keyset 分页（`nextCursor`）**

`VIDEO_LIST` 支持可选 `cursor`（上一页响应里的 `nextCursor`，格式 `<createdAt>|<id>`），走 `(created_at, id)` 索引条件，不再 `OFFSET` 扫前 N 行；旧客户端继续用 `page` 完全兼容，响应始终带 `nextCursor`。新增复合索引 `idx_status_category_created (status, category, created_at)`。

| 场景（1 万视频） | P50 | 说明 |
| --- | --- | --- |
| `page=50`（= OFFSET 588） | 18.5ms | 仍需扫前 588 行 |
| `cursor=nextCursor`（keyset） | **4.3ms** | 索引定位到游标，`page=2/50/51` 结果与游标链逐条一致（`test_phase2` 校验） |

**② 关键字搜索：MySQL 全文索引（ngram）**

`video.title` 增加 `FULLTEXT ... WITH PARSER ngram`；关键字 ≥2 字走 `MATCH(title) AGAINST ('+"kw"' IN BOOLEAN MODE)` 短语匹配，单字退回 `LIKE`。迁移脚本 `MediaServer/db/migrations/2026-12-25_phase2_indexes.sql`，`schema.sql` 同步。

| 查询（`bench_video_12`，111 条命中） | COUNT | 列表 SQL |
| --- | --- | --- |
| `LIKE '%kw%'`（改造前） | 36.0ms | 16.9ms |
| `MATCH ... AGAINST`（改造后） | **13.7ms** | **5.9ms** |

协议层实测关键字请求 p50 **41–58ms**（12-14 报告中同场景为 77ms）；`test_phase2` 校验命中数与 LIKE 子串计数一致（111 vs 111、精确词 1 条）。

**③ 上传链路卸载：线程池写盘 + 内存计数批量刷库 + 异步合并**

| 原来（每片都做） | 现在 |
| --- | --- |
| 每片 `SELECT` 任务 + `mkpath` + 同步写盘 + `UPDATE chunk_done`（1GB = 2048 SQL） | 状态放进程内 map（首个分片载入一次 + 从磁盘 `.part` 自动补齐落后进度）；写盘丢 `QThreadPool`(3 线程) 写完再主线程计数/回包；`chunk_done` 每 10 片或 200ms 批量刷库，finish/断开强刷 |
| FINISH 在事件循环里逐片 `readAll()` 合并（1GB 卡住所有人几秒） | 合并丢线程池（1MiB 缓冲边读边写），完成后回主线程入库/归档/入转码队列/失效缓存 |

**上传 256MB（256 片）期间同时探测点播列表延迟**（`tools/upload_stress.py`）：

| 阶段 | 列表延迟 |
| --- | --- |
| 分片阶段（2.05s，125 MiB/s） | p50 2.0ms / p95 5.9ms |
| 合并阶段（3.17s 拷贝 256MB） | p50 1.0ms / p95 2.2ms |
| 结束后 | p50 1.3ms / p95 1.8ms |

> 结论：合并 3 秒里事件循环仍在正常服务其它请求；改造前整个合并期间所有接口无响应。

**④ 登录：pbkdf2 + 写 token/推流凭据全部移出事件循环 + 失败限流**

登录原来在事件循环里同步算 pbkdf2 再写 `session_token` / `push_ticket` 两条记录。现在整条链路进线程池：pbkdf2 和工作线程的独立 MySQL 连接（`Db::workerDatabase()`，按线程复用）里建 token/凭据，主线程只回包。另加 Redis 失败计数：同一手机号 5 分钟内失败 10 次直接拒绝（`test_phase2` 覆盖）。

| 场景（16 并发登录） | 登录吞吐 | 期间点播列表延迟 |
| --- | --- | --- |
| 异步哈希、写库仍在主线程（中间态） | 92.8 RPS | p50 100.8ms / p95 133.1ms（被写事务堵住） |
| **哈希 + 写库都在工作线程（最终）** | **106.3 RPS** | **p50 2.0ms / p95 6.0ms / max 15.7ms** |
| 12-14 基线（全同步，报告记录上限） | ~45 RPS | — |

**⑤ 核心接口复测（Phase 2/3 之后，同口径 60s/档、预热 3s）**

| 接口 | 场景 | Phase 1 | Phase 2/3 后 |
| --- | --- | --- | --- |
| 点播列表 | 128 并发 | 1828 QPS / P99 179ms | **1989 QPS** / P99 145ms |
| 直播列表 | 128 并发 | 6930 QPS / P99 46ms | **7169 QPS** / P99 41ms |
| 点播详情 | 128 并发 | 1489 QPS / P99 218ms | **1510 QPS** / P99 192ms |
| 点播列表定速 2000 | 256 连接 | 2001.7 / P95 197ms | **2000.9 / P95 190ms / 0 错误** |

**⑥ 本阶段未做（有意保留）**

- **Phase 3-A：全量 handler 改异步 DB worker 池** —— Phase 1 后缓存命中路径已不碰 DB（列表/详情命中时 0 SQL），实测 CPU 60–70% 是瓶颈、DB 不是；全量异步化改动大、收益不明确，暂不做。
- **Phase 4 多实例 / 转码 Redis 队列** —— 单机部署下无收益（`Transcoder` 串行是 4 核上的刻意选择）；等需要多机或独立转码进程时再做。


## 七、已知限制

| 项 | 说明 |
| --- | --- |
| 传输安全 | 推流走 RTMPS(1936)、HLS 走 HTTPS(443)；**封面走 HTTP**（Qt 5.12 Win 版无 OpenSSL，见下）；业务协议 9000/8081/8082 仍为明文 |
| 封面为何不加密 | 原生客户端无"混合内容"限制，封面非敏感数据；让封面也走 HTTPS 需额外分发 3MB OpenSSL DLL，收益不抵成本。如确有需要，把 `media/coverBase` 删掉即跟随 `publicBase`，并在客户端目录放 `libssl-1_1.dll`/`libcrypto-1_1.dll` |
| 推流凭证 | 已改为登录下发的一次性凭证（`push_ticket` 表），10 分钟有效、用后即废；不再有固定密钥 |
| 存储 | 单机本地文件系统，无副本、无对象存储；盘满需人工清理 |
| 画面渲染 | 2026-12-26 起改回 CPU 软绘制（`QWidget` + `QPainter`），不再依赖 OpenGL/显卡驱动：多路 1080p 同时播放时 CPU 占用略升，但消除了 NVIDIA 驱动崩溃与显存 OOM（见 §九） |
| 删除视频 | 物理删除且无回收站：删库行（收藏/历史级联）、HLS 切片、源文件、封面；转码进行中删除不会取消转码队列，可能留下孤儿切片/封面（见 §9.5） |
| 跳转精度 | 默认 `-c copy` 切片只能切在源关键帧（5–8 秒颗粒）；开「精确跳转」重编码后为 2 秒 |
| 倍速 | 播放器只保留 UI 占位，未实现真实变速 |
| 转码 | 单队列串行，无并发与失败重试次数上限 |

## 八、许可与来源

客户端起源于课程项目 `recordvideo`（摄像头采集 + 推流），已并入本工程；`recordvideo/` 目录已移除，相关说明见 `docs/`。

## 九、客户端稳定性修复（2026-12-26）

> 起点是 12-25 / 12-26 测试时的崩溃日志：`nvoglv32.dll 0xc0000005`、`NVIDIA OpenGL Driver out of memory`、`libstdc++-6.dll 0x40000015`、`Qt5Cored.dll 0xc0000005`。每条都先定位/复现再修，复现与回归参数见 §三 调试入口。

### 9.1 画面渲染：QOpenGLWidget → QWidget 软绘制（去 OpenGL）

| | 说明 |
| --- | --- |
| 现象 | 直播工作室偶发 `nvoglv32.dll 0xc0000005`；改用 QPainter(GL) 后一分钟内出现 `NVIDIA OpenGL Driver out of memory`，随后新开播放窗黑屏、本地/收藏/历史"点不开"，最终 `libstdc++` abort |
| 根因 | QPainter 在 QOpenGLWidget 上时，每个控件各带一个 256MB `QOpenGLTextureCache`，每帧一张新图 → 多窗口/长时间播放打满 32 位进程显存；驱动 OOM 后 GL 上下文创建失败 |
| 修复 | `VideoPro/opengl/myopenglwidget.{h,cpp}` 改为普通 `QWidget`，`paintEvent` 用 `QPainter` 光栅绘制（类名保留，三处 `.ui` 不动；`QMutex` 保护帧、32 位格式归一、`update()` 只从 GUI 线程发）；`opengl/opengl.pri` 去掉 `QT += opengl` 与 `-lopengl32` |
| 回归 | `--play` 本地续播、`--shot-live` 直播预览正常出画面；`--play-multi` 4 窗并发 HLS EXIT=0 |

### 9.2 播放器流参数缺失 → FFmpeg 断言 abort

- **复现**：`--play-cycle` 高频开关 HLS 播放窗（30 轮 × 300ms 左右）→ 进程退出码 3，日志 `Assertion desc failed at src/libswscale/swscale_internal.h:670`，前面是 `Could not find codec parameters ... unspecified size`。
- **根因**：网络被打断时 `avformat_find_stream_info` 只打警告却仍返回 0，宽高 0 / 像素格式 NONE 传进 `sws_getContext`；另外找流/开解码器/音频失败等分支裸 `return`，不关输入也不置 `readThreadFinished`，下次关窗 `stop(true)` 死等 5 秒再 `terminate()`。
- **修复**（`VideoPro/videoplayer.{h,cpp}`）：
  - `QAtomicInt m_phase` 阶段门控：开流阶段（<3）`interrupt_callback` 返回 0，避免 FFmpeg 4.2 在 HTTPS open 收到中断后原地忙等卡死线程；开流成功后再响应 `quit` / `seek`
  - 启动解码线程前校验 `width > 0 && height > 0 && pix_fmt != AV_PIX_FMT_NONE`；`video_thread` 里 `sws_getContext` 失败直接退出
  - 开流后 / `find_stream_info` 后检查 `quit`；找流、开解码器、参数不完整等失败分支统一收尾（关输入 + `readThreadFinished` + Stop 状态）
  - 音频解码器缺失 / 音频设备打开失败降级为无声播放；SDL2 设备失败判断由 `< 0` 改为 `== 0`
  - `stop()` 不再 `terminate()`，只 `wait(4000)`；`setFileName()` 在上一轮线程未退时拒绝开播
- **回归**：`--play-cycle` 30 轮 × 300ms × 3 次、40 轮 × 350ms，全部 EXIT=0、无断言。

### 9.3 预览 / 播放窗口线程：卡顿与悬空指针崩溃

- `PreviewPlayer::stopPreview()` 从 `wait(2500) + terminate` 改为**只置 abort 立即返回**（原来鼠标划过卡片每次停预览都会卡 GUI 数秒）；`Dialog::~Dialog()` 在线程未退时断连并等 `finished` 后 `deleteLater`，不硬删运行中的 `QThread`。
- 预览对象的回收统一由 `VideoMenu::startHoverPreview` 连接 `finished`：**先从 `m_previews` 摘掉（比对指针）并清悬停状态，再 `deleteLater`**；`stopHoverPreview` 只断 `frameReady` 连接。
  之前让 `PreviewPlayer` 自己在 `finished` 时 `deleteLater`，悬停的卡片视频被删（HLS 404 / 超时）预览线自己先结束时对象被删而表里留悬空指针，下一次 `stopHoverPreview` 的 `disconnect(player, ...)` 踩已释放内存 → 崩溃在 `Qt5Cored.dll 0xc0000005 @ QObject::disconnect`。
- **回归**：`--preview-abort` 8 轮 stop 22–69ms 全部 `finished=1`；`--preview-cycle` 8 张 EXIT=0。

### 9.4 上传队列：删掉视频后同一文件传不了

| | 说明 |
| --- | --- |
| 现象 | 上传 → 首页/推荐页出现 → 右键删除 → 再选同一个文件，没有任何反应 |
| 根因 | `UploadManager::addFiles()` 按路径跳过"队列里已有"的任务（已完成也算），任务完成后又一直留在 `m_tasks` 里；`pb_startUpload` 只在 `count()==0` 时弹选文件框；入队 0 条时静默返回 |
| 修复（`net/uploadmanager.cpp`、`videomenu.cpp`） | 只跳过在途任务（等待 / 上传中 / 转码中）；同一路径的「已完成 / 失败」旧任务**原地重置**为「等待中」再传（表格同一文件只保留一行）；没有待传 / 在传任务时点「开始上传」会先弹选文件框；入队失败弹提示 |
| 服务端 | 无需改动：没有内容级去重；删除后旧 `upload_task` 为 `status=1` 不参与续传匹配，重新上传会新建 uploadId 与 video |

### 9.5 删除视频的定义（对照）

首页/推荐卡片右键「删除视频」（`C2S_VIDEO_DELETE 0x0044` → `videohandler::handleVideoDelete`）是**物理删除**，只有上传者本人可删（服务端按 `uid` 再校验一次）。删除内容：`video` 行（`favorite` / `watch_history` 外键 `ON DELETE CASCADE` 一起删）、`/var/media/hls/<分类>/<vid>/` 整个切片目录、`raw_path` 源文件（`/var/media/categories/<分类>/<vid>.<ext>`）、`/var/media/cover/<vid>.jpg`，并失效 `vp:detail:<vid>` 与列表/总数/推荐池缓存。无软删除、不可恢复；`upload_task` 记录保留；正在转码时删除不会取消转码队列（可能留下孤儿切片/封面，属已知小缺口）。

## 十、版本记录

| 版本 | 日期 | 说明 |
| --- | --- | --- |
| **v1.1** | 2026-12-26 | 服务端 Phase 1–4 性能优化（Redis 读缓存 + 熔断降级、游标分页与 ngram 全文索引、上传/登录线程池卸载、登录失败限流，见 §6.7 / §6.8）；客户端稳定性修复（去 OpenGL 改软绘制、FFmpeg 断言 abort、预览/播放线程退出治理、删除后可重传同一文件，见 §九） |
| v1.0 | 2026-11-18 | 首个完整交付版本（`794d49b`，tag `v1.0`） |
