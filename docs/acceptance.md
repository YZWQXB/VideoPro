# VideoPro 验收单

**日期：** 2026-11-15（含补测）
**环境：** 客户端 Windows（Qt 5.12.11 MinGW32）/ 服务端 Ubuntu 22.04 `192.168.81.130`（Qt 5.15.3 + MySQL 8.0.46 + nginx-rtmp）

图例：✅ 已实测通过　❌ 实测未通过　⚠️ 未实测（代码就绪）

| # | 验收项 | 结果 | 证据 |
| --- | --- | --- | --- |
| 1 | 注册新号并登录 | ✅ | `test_auth.py` 11 项；库里 `pwd_hash=ab9ddc3b…`，非明文也非裸 SHA-256 |
| 2 | 错误密码被拒且提示 | ✅ | `p1_login_error.png`（红字「账号或密码错误」） |
| 3 | 首页列表来自服务端 | ✅ | `p2_home_ok.png`，3 列铺满 |
| 4 | 搜索命中与空态 | ✅ | `p2_search2.png` 搜「同步」得 1 条；接口层 `total=0` |
| 5 | 播放 HLS | ✅ | `p2_play.png` 播到 `00:00:04 / 00:00:08` |
| 6 | 上传任务跑通 | ✅ | `test_upload.py` 3 片 → 合并 → 转码 8s → HLS 200；`p3_upload2.png`「已完成」 |
| 7 | **断点续传** | ✅ | `test_upload_edge.py`：发 1 片后断开 → 新连接 INIT 复用同一 `uploadId` 且 `chunkDone=1` → 续传完成 |
| 8 | **上传反例** | ✅ | 跳号 `1007`、长度不符 `1001`、未收齐就 FINISH `1007` |
| 9 | **转码失败处理** | ✅ | 文本冒充 mp4 上传 → 入库 `status=2`、不进列表；重启后 `resumePending` 能续跑 `status=0` 的残留任务 |
| 10 | 收藏 / 取消收藏 | ✅ | `test_social.py` toggle 两次正确；`p4_fav3.png` 2 张卡片 |
| 11 | 观看历史与进度回拖 | ✅ | `p4_history2.png`「已看 87%」；接口层 83 未被 30 覆盖 |
| 12 | 本地媒体库扫描 | ✅ | `p4_library6.png`：`upload_sample / 0:08 / 0.1MB` 入库 |
| 13 | **增量扫描** | ✅ | 二次扫描 `p4_lib_incr.png`：状态栏「扫描完成，新增 0 个」，表格仍有 1 行 |
| 14 | **续播位置** | ❌ | HLS 上 `seek` 后黑屏且停在 `00:00:00`；本地 mp4 总时长也读不到（`00:00:00`），`SIG_TotalTime` 未触发 seek。属播放器内核既有短板，非本次改造引入 |
| 15 | 推流鉴权（错 key） | ✅ | ffmpeg 推 `1_wrongkey` 报 `Input/output error` |
| 16 | 推流鉴权（对 key） | ✅ | 日志 `[live] publish started`；HLS 200 |
| 17 | 客户端推流 | ✅ | `p5_push.png`：标题「直播中 00:00:04」，桌面+摄像头画中画 |
| 18 | 直播页列表与角标 | ✅ | `p5_live.png` 1 张「直播中」卡片；停播后 `LIVE_LIST` 归 0 |
| 19 | 双击直播卡片播放 | ⚠️ | 与点播共用 `playMedia`，未单独点过 |
| 20 | **心跳与断线重连** | ✅ | 停服务端 → 日志 `disconnected` + 两次 `Connection refused`；起服务端后自动 `connected`（退避生效） |
| 21 | systemd 托管 | ✅ | `systemctl is-active` 三项 `active`，9000/8081/80/1935 在听 |
| 22 | **VM 整机重启自愈** | ✅ | 重启两次：第一次发现 nginx `disabled` 未自启 → `enable` 后二次重启，三项 `active` + 4 端口 |
| 23 | **换机运行** | ✅ | 清空 `PATH`（只留 `C:\Windows\System32`）后 `--shot` 仍能启动出图（`portable.png`，134 KB） |

**统计：** 20 项通过、1 项未通过（续播）、2 项未实测（双击直播卡片、拖拽/取消交互）。

## 补测中发现并修掉的问题

| 问题 | 根因 | 修复 |
| --- | --- | --- |
| 断点续传的视频转码失败（`exit=0` 却判失败） | `/var/media/hls` 是 `nobody:xiaobai 755`，服务端以 `xiaobai` 运行，组内有读无写 → ffmpeg 写不进切片目录 | `chmod 775` + `chmod -R g+w`（nginx 用 owner、服务端用 group） |
| VM 重启后 nginx 不自启 | 之前只 `restart` 没 `enable` | `systemctl enable --now nginx`，二次重启已验证 |
| 增量扫描误报"新增 N 个" | 把"扫到几个文件"当成了"新增几个" | 主线程只对真正入库的计数（`m_scanAdded`） |

## 仍未闭环的一项：续播

`Dialog::playMedia(url, title, startSec)` 的链路是通的（`m_pendingSeek` → `SIG_TotalTime` 到达后 `seek`），但卡在两处：

1. **本地 mp4 的 `SIG_TotalTime` 没到**：播放器窗口里总时长显示 `00:00:00`，所以 `m_pendingSeek` 永远不会被消费。
2. **HLS 上 `seek` 后黑屏**：`av_seek_frame` 在切片流上跳转后解码没恢复。

这两点都在 `videoplayer.cpp`（播放器内核）里，不在本次界面/业务改造范围内。
要修得动内核：本地文件改为在 `avformat_find_stream_info` 后直接广播时长；网络流要么禁用续播、要么改成"重开时从指定 ts 切片加载"。

## 剩余的交互类项

`拖拽上传`、`取消上传`、`双击直播卡片` 三项需要人工点击，命令行覆盖不到。代码路径与已验证的分支相同（`addUploadFiles` / `cancelAll` / `playMedia`），风险低但未实测。
