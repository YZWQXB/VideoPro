# VideoPro / MediaServer

一个自建的「视频点播 + 直播」完整链路：Windows 桌面客户端（Qt Widgets）+ Linux 服务器（Qt Core + MySQL + nginx-rtmp）。

- 客户端：浏览/搜索/收藏/观看历史、上传（分片续传）、内置播放器、电视频道、直播推流工作室
- 服务端：账号体系、视频元数据、HLS 转码队列、上传会话、直播房间注册与状态推送（WebSocket）、nginx 静态分发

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
- 调试入口：`--shot <png> <page>`、`--play <url> <png>`、`--seek-test <url> "5,30,60"`、`--shot-live <png>`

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

### 6.5 优化方向（按收益/成本排序，尚未实施）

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

## 七、已知限制

| 项 | 说明 |
| --- | --- |
| 传输安全 | 推流走 RTMPS(1936)、HLS 走 HTTPS(443)；**封面走 HTTP**（Qt 5.12 Win 版无 OpenSSL，见下）；业务协议 9000/8081/8082 仍为明文 |
| 封面为何不加密 | 原生客户端无"混合内容"限制，封面非敏感数据；让封面也走 HTTPS 需额外分发 3MB OpenSSL DLL，收益不抵成本。如确有需要，把 `media/coverBase` 删掉即跟随 `publicBase`，并在客户端目录放 `libssl-1_1.dll`/`libcrypto-1_1.dll` |
| 推流凭证 | 已改为登录下发的一次性凭证（`push_ticket` 表），10 分钟有效、用后即废；不再有固定密钥 |
| 存储 | 单机本地文件系统，无副本、无对象存储；盘满需人工清理 |
| 跳转精度 | 默认 `-c copy` 切片只能切在源关键帧（5–8 秒颗粒）；开「精确跳转」重编码后为 2 秒 |
| 倍速 | 播放器只保留 UI 占位，未实现真实变速 |
| 转码 | 单队列串行，无并发与失败重试次数上限 |

## 八、许可与来源

客户端起源于课程项目 `recordvideo`（摄像头采集 + 推流），已并入本工程；`recordvideo/` 目录已移除，相关说明见 `docs/`。
