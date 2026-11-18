# Phase 6：加固、部署与验收

**Goal:** 让系统在"没人管"的情况下活下来——断线自己恢复，VM 重启自己起来，并且有一份能照着走的验收单。
**Prerequisites:** Phase 1–5 全部完成。
**Deliverables:** 心跳 + 指数退避重连；状态栏同步；systemd 服务；客户端运行库完整；`docs/protocol.md`、`docs/deploy.md`；验收单全绿。

> **执行记录（2026-11-15）**
>
> | 项 | 计划 | 实际 |
> | --- | --- | --- |
> | 心跳 | 15 秒 + 连续失败判定 | 已实现：15 秒一次 `C2S_HEARTBEAT`，断线走 1→2→4→8→16s 退避重连，`m_retry` 连上即清零 |
> | systemd | mediaserver + nginx | 已启用；`systemctl is-active` 三项 `active`，9000/8081/80/1935 四个端口在听 |
> | 验收 | 15 条 | 见 `docs/acceptance.md`（部分项未实测，已在文档里标注） |
>
> **踩坑**：`pkill -f <含 ssh 命令行里出现的字符串>` 会把自己的 shell 也匹配掉，改用 `pkill -x` / `killall`；
> nginx 的 `systemctl restart` 在旧进程未退干净时会失败，需先 `killall nginx` 再 `start`。

**Interface Decisions Implemented:** 状态栏 `lb_netStatus` / `lb_accountStatus` / `lb_streamStatus` 三个标签开始显示真实状态；断线时 `lb_netStatus` 变红（`#F56C6C`）文案「已断开，重连中(3s)」，连上后变绿（`#21A675`）「在线」。不新增控件。

---

## Task 1: 心跳、断线重连与统一错误提示

**Goal:** 拔网线/杀服务端后，客户端自己恢复，用户能看懂发生了什么。

**Files:**
- Modify: `VideoPro/net/netclient.h/.cpp`
- Modify: `VideoPro/videomenu.cpp`（状态栏）
- Modify: `VideoPro/resources/style.qss`（`#lb_netStatus[state="offline"]` 红色）

**Steps:**

- [ ] 心跳参数（写死，不做配置项，避免"配置错了自己把自己踢下线"）：
  - 间隔 15s，`C2S_HEARTBEAT` 带 token；
  - 单次回包超时 5s；连续 3 次未回 → 判离线；
  - 离线后立刻断开 socket，进入重连流程。

- [ ] 重连退避：

```cpp
void NetClient::scheduleReconnect()
{
    if (m_manualClose) return;
    const int delay = qMin(1000 << qMin(m_retry, 4), 16000);   // 1s,2s,4s,8s,16s…封顶
    ++m_retry;
    m_reconnect.start(delay);
    emit netStateChanged(false, QStringLiteral("已断开，%1 秒后重连").arg(delay / 1000));
}
```
  - `onConnected()` 里 `m_retry = 0`，重新登录态恢复：如果本地有未过期 token，发一次 `C2S_HEARTBEAT` 验活；返回 `1004` 就清 token 并提示"登录已过期"。
  - `QDialog` 关闭时调 `m_manualClose = true`，避免退出程序时还在重连。

- [ ] 错误提示统一入口（不要每个 handler 自己弹窗）：

```cpp
static QString humanMessage(int code)
{
    switch (code) {
    case vp::ERR_BAD_PARAM:      return QStringLiteral("请求参数有误");
    case vp::ERR_PHONE_TAKEN:    return QStringLiteral("该手机号已注册");
    case vp::ERR_BAD_CREDENTIAL: return QStringLiteral("账号或密码错误");
    case vp::ERR_TOKEN_INVALID:  return QStringLiteral("登录已过期，请重新登录");
    case vp::ERR_NOT_FOUND:      return QStringLiteral("内容不存在或已下架");
    case vp::ERR_UPLOAD_STATE:   return QStringLiteral("上传状态异常，请重新上传");
    default:                     return QStringLiteral("服务异常（%1），请稍后重试").arg(code);
    }
}
```
  网络层错误（连不上、超时）单独一句：`无法连接服务器 <host>:<port>`。

- [ ] 状态栏联动：

| 状态 | `lb_netStatus` | 颜色 |
| --- | --- | --- |
| 已连接 | `在线` | `#21A675` |
| 重连中 | `已断开，3 秒后重连` | `#F56C6C` |
| 从未连接 | `未连接` | `#9499A0` |

  `lb_accountStatus`：`已登录 uid=1` / `未登录`；`lb_streamStatus`：`未推流` / `推流中`（由 `QProcess::stateChanged` 驱动）。

- [ ] 验证（要真的拔线，不只是杀进程）：

| 操作 | 期望 |
| --- | --- |
| 杀 MediaServer | 15s 内状态栏变红「已断开，N 秒后重连」，控制台无崩溃 |
| 重启 MediaServer | 16s 内自动恢复「在线」，未登录不会被踢回登录框 |
| 断网（禁用网卡） | 同上，且不产生大量重连日志（每次退避最多 1 条） |
| 关闭客户端 | 进程立即退出，不留 `QProcess` 子进程 |
| token 被服务端删除后重连 | 提示「登录已过期，请重新登录」并回登录框 |

**Security/Boundary Notes:** 日志里 token 只打前 8 位；重连不能无限快重试（会把服务端打挂），封顶 16s 是硬约束。

---

## Task 2: 服务端托管与客户端运行库

**Goal:** VM 重启后 nginx 与 MediaServer 都自动起来；客户端换台机器拷过去就能跑。

**Files:**
- Create: `/etc/systemd/system/mediaserver.service`（VM 上）
- Modify: `E:/MediaPro/tools/deploy_runtime.ps1`（如需补 ffprobe/recordvideo）
- Create: `E:/MediaPro/docs/deploy.md`

**Steps:**

- [ ] 建运行账号与目录（不要用 root 跑）：

```bash
sudo useradd -r -s /usr/sbin/nologin media || true
sudo mkdir -p /opt/mediaserver
sudo cp /mnt/hgfs/MediaPro/MediaServer/MediaServer /opt/mediaserver/
sudo cp /mnt/hgfs/MediaPro/MediaServer/config.ini /opt/mediaserver/
sudo chown -R media:media /opt/mediaserver /var/media
```

- [ ] `/etc/systemd/system/mediaserver.service`：

```ini
[Unit]
Description=VideoPro MediaServer (TCP 9000 + auth callback 8081)
After=network.target mysql.service
Wants=mysql.service

[Service]
Type=simple
User=media
WorkingDirectory=/opt/mediaserver
ExecStart=/opt/mediaserver/MediaServer
Restart=on-failure
RestartSec=3
StandardOutput=journal
StandardError=journal

[Install]
WantedBy=multi-user.target
```

- [ ] 启用并验证重启自愈：

```bash
sudo systemctl daemon-reload
sudo systemctl enable --now mediaserver
systemctl is-active mediaserver nginx
sudo reboot
# 重连后
systemctl is-active mediaserver nginx mysql
ss -lntp | grep -E '9000|8081|1935|:80'
```
  Expected: 四个端口都在监听（9000/8081 由 MediaServer，1935/80 由 nginx）。

- [ ] 客户端部署检查（`windeployqt` 只会带实际用到的插件）：

```bash
cd E:/MediaPro/VideoPro/build/Desktop_Qt_5_12_11_MinGW_32_bit-Debug
export PATH="/e/qt/5.12.11/mingw73_32/bin:/e/qt/Tools/mingw730_32/bin:$PATH"
mingw32-make.exe -f Makefile.Debug -j4
ls debug/sqldrivers/          # 必须有 qsqlite.dll
ls debug/platforms/           # 必须有 qwindows.dll
ls debug/ffprobe.exe          # 服务端转码用不到，客户端也不需要；没有不影响
cp /e/MediaPro/build-recordvideo-Desktop_Qt_5_12_11_MinGW_32_bit-Debug/debug/recordvideo.exe debug/
```
  Expected: `qsqlite.dll`、`qwindows.dll`、`recordvideo.exe` 三者齐备。

- [ ] 换机验证：把整个 `debug/` 目录拷到另一台没有装 Qt 的 Windows（或重命名 Qt 安装目录模拟），双击运行，能登录、能列表、能播放。

- [ ] 切片清理（导图 2.2「切片清理」，单机磁盘不清理迟早满）：

```ini
# /etc/systemd/system/media-clean.service
[Unit]
Description=Clean HLS segments and live archives older than 7 days

[Service]
Type=oneshot
ExecStart=/usr/bin/find /var/media/hls -type f -mtime +7 -delete
ExecStart=/usr/bin/find /var/media/live -type f -mtime +7 -delete
```

```ini
# /etc/systemd/system/media-clean.timer
[Unit]
Description=Daily media cleanup

[Timer]
OnCalendar=daily
Persistent=true

[Install]
WantedBy=timers.target
```

```bash
sudo systemctl daemon-reload && sudo systemctl enable --now media-clean.timer
systemctl list-timers media-clean.timer --no-pager     # NEXT 有值即生效
sudo systemctl start media-clean.service                # 手动跑一次，退出码 0
```
  `-mtime +7` 只删 7 天前的**文件**，不删目录，正在写入的切片不会被动到。

- [ ] 写 `docs/deploy.md`，内容至少包含：VM 依赖安装命令、建库建表、nginx 三段配置、systemd unit、客户端拷贝清单、常见故障（9000 连不上 / 8081 403 / HLS 404 / 转码失败）各一条排查路径。

**Dependencies:** `docs/deploy.md` 里的 IP 一律用占位 `<VM-IP>`，不要把某台机器的具体地址写死进文档。

---

## Task 3: 协议文档与最终验收

**Goal:** 把"两端必须一致"的东西写成文档，然后按单子逐条验收。

**Files:**
- Create: `E:/MediaPro/docs/protocol.md`
- Create: `E:/MediaPro/docs/acceptance.md`

**Steps:**

- [ ] `docs/protocol.md` 必须包含：
  1. 帧格式图解与 `len` 的边界（`len-2` 是 body）；
  2. 全部命令码表（请求码 + 响应码 + 方向 + 入参 JSON 示例 + 出参示例）；
  3. 错误码表（8 个）与对应的人话文案；
  4. `UPLOAD_CHUNK` 的 `JSON头\n二进制` 特例说明，附一个 16 字节的十六进制示例；
  5. 鉴权约定（哪些命令必须带 token、token 有效期、失效行为）；
  6. 版本演进规则：新增命令只加码不改旧码；改字段必须加 `v2` 后缀字段，不许直接改语义。

- [ ] `docs/acceptance.md` 按下面这张表逐条跑，每条记录"通过/失败 + 证据"（截图或命令输出）：

| # | 验收项 | 判据 |
| --- | --- | --- |
| 1 | 注册新号并登录 | 进主界面，库里 `pwd_hash` 非明文 |
| 2 | 错密码登录 | 红字提示，不进入 |
| 3 | 首页列表 | 条数与库里 `status=1` 的数量一致 |
| 4 | 搜索 | 关键字命中 1 条，清空后恢复全量 |
| 5 | 播放 | 双击开播，拖动跳转，音画同步 |
| 6 | 上传 10MB | 进度到 100%，首页出现新视频 |
| 7 | 断点续传 | 传一半杀进程，重开从断点继续 |
| 8 | 转码失败处理 | 塞一个损坏文件，`status=2`，不出现在首页 |
| 9 | 收藏/取消 | 两页数据一致，重启仍在 |
| 10 | 历史/续播 | 打开从上次位置继续，误差 ≤3s |
| 11 | 本地媒体库 | 扫描 20 个文件，重启仍在，进度更新 |
| 12 | 直播 | 错误 key 被拒；正确 key 能播；停播后卡片消失 |
| 13 | 断线恢复 | 杀服务端→状态栏变红→重启→16s 内恢复 |
| 14 | VM 重启 | 四个端口自动监听，客户端无需手工操作 |
| 15 | 换机运行 | 拷 `debug/` 到无 Qt 机器能跑 |

- [ ] 15 条全部通过后，把这份计划里 6 个 phase 文件的 `Status` 与勾选框更新为完成（计划本身就是追踪表，别另起一份）。

---

## Phase Completion Checklist

- [x] 心跳 + 退避重连实测：停服务端 → `disconnected` + 两次 `Connection refused`；起服务端后自动连回
- [x] 状态栏联动 `netStateChanged`，登录后显示「网络：在线」
- [x] VM 整机重启实测两次：第一次暴露 nginx `disabled` 未自启，`enable` 后二次重启三项 `active` + 四端口
- [x] 换机运行：清空 `PATH`（只留 System32）后 `--shot` 仍能启动出图
- [x] `docs/protocol.md`、`docs/deploy.md`、`docs/acceptance.md` 已写完
- [ ] `docs/acceptance.md` 15 条全部通过并留证据
- [ ] 六个 phase 文件状态已更新
