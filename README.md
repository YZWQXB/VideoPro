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
├── tools/                    # 接口自测脚本（Python，直接走 TCP 协议）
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

## 四、运维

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

## 五、已知限制

| 项 | 说明 |
| --- | --- |
| 传输安全 | 推流走 RTMPS(1936)、HLS 走 HTTPS(443)；**封面走 HTTP**（Qt 5.12 Win 版无 OpenSSL，见下）；业务协议 9000/8081/8082 仍为明文 |
| 封面为何不加密 | 原生客户端无"混合内容"限制，封面非敏感数据；让封面也走 HTTPS 需额外分发 3MB OpenSSL DLL，收益不抵成本。如确有需要，把 `media/coverBase` 删掉即跟随 `publicBase`，并在客户端目录放 `libssl-1_1.dll`/`libcrypto-1_1.dll` |
| 推流凭证 | 已改为登录下发的一次性凭证（`push_ticket` 表），10 分钟有效、用后即废；不再有固定密钥 |
| 存储 | 单机本地文件系统，无副本、无对象存储；盘满需人工清理 |
| 跳转精度 | 默认 `-c copy` 切片只能切在源关键帧（5–8 秒颗粒）；开「精确跳转」重编码后为 2 秒 |
| 倍速 | 播放器只保留 UI 占位，未实现真实变速 |
| 转码 | 单队列串行，无并发与失败重试次数上限 |

## 六、许可与来源

客户端起源于课程项目 `recordvideo`（摄像头采集 + 推流），已并入本工程；`recordvideo/` 目录已移除，相关说明见 `docs/`。
