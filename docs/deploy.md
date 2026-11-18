# VideoPro 部署手册

**环境：** Windows 宿主机（客户端）+ VMware Ubuntu 22.04（服务端，`192.168.81.130`）
**服务端代码：** 宿主机 `E:/MediaPro/MediaServer/` → 同步到 VM `~/videopro/`

---

## 1. VM 一次性准备

```bash
sudo apt-get update
sudo apt-get install -y build-essential qtbase5-dev qtbase5-dev-tools \
                        libqt5sql5-mysql mysql-server ffmpeg
```

校验：`qmake -v` 有输出、`systemctl is-active mysql` 为 `active`、`ffmpeg -version` 有输出。

## 2. 数据库

```bash
# 建库建表（用系统维护账号，root 未设密码）
mysql -udebian-sys-maint -p<见 /etc/mysql/debian.cnf> < db/schema.sql

# 业务账号：只授权 videopro 库
sudo mysql -e "CREATE USER IF NOT EXISTS 'vp'@'localhost' IDENTIFIED BY 'vp_pass_2026';"
sudo mysql -e "CREATE USER IF NOT EXISTS 'vp'@'127.0.0.1' IDENTIFIED BY 'vp_pass_2026';"
sudo mysql -e "GRANT ALL PRIVILEGES ON videopro.* TO 'vp'@'localhost';"
sudo mysql -e "GRANT ALL PRIVILEGES ON videopro.* TO 'vp'@'127.0.0.1'; FLUSH PRIVILEGES;"
```

演示数据（可选）：`mysql -uvp -p... -D videopro < db/seed.sql`

## 3. 编译与同步

源码在宿主机改，编在 VM 里做（需要 Linux 产物）：

```bash
# 宿主机
cd E:/MediaPro/MediaServer
tar czf - --exclude=.git . | ssh <vm> 'tar xzf - -C ~/videopro'
cd E:/MediaPro/shared && tar czf - protocol | ssh <vm> 'tar xzf - -C ~/videopro/shared'

# VM
cd ~/videopro && qmake && make -j4      # 产出 ./videopro
```

## 4. 媒体目录与权限

```bash
sudo mkdir -p /var/media/{raw,hls,cover,live}
sudo chown -R $USER:$USER /var/media
sudo chmod -R a+rX /var/media
```

**`/var/media/hls` 和 `/var/media/live` 必须两个用户都能写**：点播切片由 mediaserver（`xiaobai`）写，直播切片与录像由 nginx worker（`nobody`）写。
实际做法是「owner=nobody、group=xiaobai、权限 775」：

```bash
sudo chown nobody:xiaobai /var/media/hls /var/media/live
sudo chmod 775 /var/media/hls /var/media/live
```

只给 755 会出现「转码 10 秒后 status=2，日志里 `[transcode] failed vid=N exit=0`」——ffmpeg 退出码是 0，但切片根本写不进去。

## 5. nginx（含 rtmp）

配置文件：`MediaServer/deploy/nginx.conf`（已含 `/hls`、`/cover`、`application live` 与 `on_publish`）。

```bash
sudo cp MediaServer/deploy/nginx.conf /usr/local/nginx/conf/nginx.conf
sudo cp /usr/local/nginx/conf/nginx.conf{,.bak-$(date +%Y%m%d-%H%M%S)}   # 改之前先备份
sudo /usr/local/nginx/sbin/nginx -t && sudo systemctl restart nginx
```

关键片段：

```nginx
application live {
    live on;
    hls on;  hls_path /var/media/hls;  hls_fragment 3;
    record all;  record_path /var/media/live;  record_unique on;
    on_publish      http://127.0.0.1:8081/publish;
    on_publish_done http://127.0.0.1:8081/unpublish;
}
location /hls   { root /var/media; types { application/vnd.apple.mpegurl m3u8; video/mp2t ts; } }
location /cover { root /var/media; expires 7d; }
```

## 6. systemd

两个单元文件已就位（`/etc/systemd/system/`）：

- `mediaserver.service`：`User=xiaobai`、`WorkingDirectory=/home/xiaobai/videopro`、`Restart=on-failure`
- `nginx.service`：`Type=forking`、`PIDFile=/usr/local/nginx/logs/nginx.pid`

```bash
sudo systemctl daemon-reload
sudo systemctl enable --now mediaserver nginx mysql
systemctl is-active mediaserver nginx mysql     # 三个 active
ss -lnt | grep -E ':9000|:8081|:80 |:1935'      # 四个端口都在听
```

## 7. 客户端

```bash
cd E:/MediaPro/VideoPro/build/Desktop_Qt_5_12_11_MinGW_32_bit-Debug
export PATH="/e/qt/5.12.11/mingw73_32/bin:/e/qt/Tools/mingw730_32/bin:$PATH"
qmake.exe ../../VideoPro.pro -spec win32-g++ && mingw32-make.exe -f Makefile.Debug -j4
```

编译后 `QMAKE_POST_LINK` 会自动把 Qt 插件、FFmpeg、SDL2、OpenCV 的 DLL 拷到 `debug/`。
启动时用 `--server <VM-IP>:9000` 或改设置页的「业务服务器」地址。

> **注意**：客户端启动时调了 `QNetworkProxyFactory::setUseSystemConfiguration(false)`。
> 如果去掉这行，开着 Clash 等代理工具时连 `192.168.x` 会报 `The proxy type is invalid`。

## 8. 常见故障

| 现象 | 原因 | 处理 |
| --- | --- | --- |
| 客户端提示「无法连接服务器」 | 9000 没起 / 防火墙 | `systemctl status mediaserver`；`ss -lnt \| grep 9000` |
| 登录返回 1004 | token 过期或没带 | 重新登录；检查 `NetClient::m_user.token` |
| 上传报「写入分片失败」 | `/var/media` 不属于运行用户 | `sudo chown -R $USER:$USER /var/media` |
| 视频一直不出现 | 转码失败 | `journalctl -u mediaserver -n 50`；看 `raw/` 文件是否完整 |
| HLS 404 | 切片没生成 / 路径不对 | 等 3 秒再试；`ls /var/media/hls/<id>/` |
| 推流报 I/O error | 推流 key 不对（403） | 流名必须是 `<uid>_<publishKey>`，见 `config.ini` 的 `[live] publishKey` |
| `QMYSQL driver not loaded` | 缺驱动插件 | `sudo apt install libqt5sql5-mysql` |

## 8.5 VM 里的 Qt 工具链（用 IDE 编译时才需要看）

| 项 | 值 |
| --- | --- |
| 系统 Qt | **5.15.3**（apt 安装，`/usr/bin/qmake`） |
| Qt Creator | **6.0.2**（apt 安装，应用菜单里的 “Qt Creator”） |
| MySQL 驱动 | `libqt5sql5-mysql`（缺了会报 `QMYSQL driver not loaded`） |
| 旧版本 | `~/Qt5.9.9/`（含独立的 Qt Creator 5.9.9）——**不要用** |

**为什么不能用 5.9.9**：`service/crypto.cpp` 用了 `QPasswordDigestor`（Qt 5.12 引入），5.9.9 里根本没有这个头文件。
`videopro.pro` 开头加了版本守卫，选错套件会直接报：

```
Project ERROR: videopro 需要 Qt 5.12 及以上（用到 QPasswordDigestor），当前是 Qt 5.9.9。请选 Qt 5.15.3 套件。
```

### 「点开 Qt Creator 还是 5.9」的完整成因（已修）

这是三层叠加，只改一层都不够：

1. **本地快捷方式硬编码了旧路径**：`~/.local/share/applications/org.qt-project.qtcreator.desktop` 里写着
   `Exec="/home/xiaobai/Qt5.9.9/Tools/QtCreator/bin/qtcreator"`，它会**覆盖**系统菜单项，所以从应用菜单点开永远是旧版 4.11。
   → 已删除该文件（备份在 `/tmp/qtcreator.desktop.bak`）。
2. **旧 IDE 二进制还在**：`~/Qt5.9.9/Tools/QtCreator/bin/qtcreator`（4.11，只认它自带的 5.9.9 套件）。
   → 已改名为 `qtcreator.disabled`（Qt 5.9.9 库本身保留）。
3. **`/usr/bin/qmake` 是 qtchooser 包装**，不是真二进制；部分 IDE 识别不了。
   → 真实路径是 `/usr/lib/qt5/bin/qmake`。

### 现在怎么用

1. 应用菜单点 **Qt Creator**（现在指向 `/usr/bin/qtcreator`，即 6.0.2）；
2. 打开 `~/videopro/videopro.pro`；
3. `Configure Project` 页选那个 **Desktop** 套件（绑的是 Qt 5.15.3）。
   IDE 自动检测需要约 40 秒才把 Tools/Kits 补齐，第一次打开时窗口里先空着是正常的。

独立配置目录启动（避免和旧版配置互串）：

```bash
~/.local/bin/qtcreator6            # 等价于 qtcreator -settingspath ~/.config/QtCreator6
```

### 命令行构建（最稳，不依赖 IDE）

```bash
cd ~/videopro && ./build.sh        # 已放在项目里，内部固定用 /usr/lib/qt5/bin/qmake
```

手动等价写法：

```bash
/usr/lib/qt5/bin/qmake && make -j4 && ./videopro
```

## 8.6 在 IDE 里运行服务端（会踩的四个坑）

**① 找不到 config.ini**

`main.cpp` 的查找顺序（命中即停）：

1. 命令行第一个参数：`./videopro /path/to/config.ini`
2. 当前工作目录 `./config.ini`
3. 可执行文件所在目录
4. 从可执行文件目录往上最多 4 层的 `config.ini` 或 `videopro/config.ini`

所以 IDE 的 `build-videopro-Desktop-Debug/` 里直接跑也能找到 `~/videopro/config.ini`，不用手工拷贝。
全找不到时会打印尝试过的全部路径再退出。

**② 端口被 systemd 的服务占着**

IDE 里点运行会报：

```
[server] listen 0.0.0.0:9000 failed: The bound address is already in use
  1) 停掉常驻服务：sudo systemctl stop mediaserver
  2) 换端口跑这一份：VP_PORT=9100 VP_AUTH_PORT=8181 ./videopro
```

因为 `mediaserver.service` 常驻占着 9000/8081。两条出路，按需要选：

| 方式 | 命令 | 客户端怎么连 |
| --- | --- | --- |
| **A. 让 IDE 实例占 9000**（推荐，客户端不用改） | `sudo systemctl stop mediaserver`，调完 `sudo systemctl start mediaserver` | `--server <VM_IP>:9000` 不变 |
| **B. 保留常驻服务，IDE 实例换端口** | `VP_PORT=9100 VP_AUTH_PORT=8181 ./videopro` | 客户端要加 `--server <VM_IP>:9100` |

`VP_PORT` / `VP_AUTH_PORT` 是环境变量，优先于 `config.ini` 的 `server/port`、`server/authHttpPort`；
设了会在日志里打一行 `[main] VP_PORT 覆盖端口: 9100`，方便确认生效。

### 方式 B 的推荐落地：用带环境的启动器打开 IDE

不要去 `Projects → Run → Environment` 里手填（新版 Qt Creator 的入口在
`Projects → Run → Environment` 下的 `Details`，容易点不到）。**Qt Creator 会把自己的环境变量原样传给被运行的程序**，
所以只要启动 IDE 时就带上变量，之后点 Run 自动就是 9100：

```bash
~/.local/bin/videopro-ide          # 内部 export VP_PORT=9100 VP_AUTH_PORT=8181 后 exec qtcreator
```

桌面菜单里对应的入口叫 **“Qt Creator (videopro, 9100)”**，文件是
`~/.local/share/applications/qtcreator-videopro.desktop`。
（系统菜单里那个普通的 “Qt Creator” 不带变量，用它运行会去抢 9000 而失败。）

验证方式：

```bash
# IDE 里点 Run 之后
ss -lnt | grep -E ':9000|:9100'      # 两个端口应同时存在
pgrep -af build-videopro             # IDE 起的进程
PID=$(pgrep -x videopro | tail -1); tr '\0' '\n' < /proc/$PID/environ | grep VP_
```

实测结果：IDE 内 Ctrl+R 起的实例监听 `9100`，systemd 的常驻实例仍在 `9000`，`test_auth.py` 对 9100 跑 11 项全过。

**方式 B 的两个副作用（要提前知道）**

1. **客户端要改端口**：设置页把“端口”从 9000 改成 9100（IP 不变），或用 `--server <VM_IP>:9100`。
   实测客户端连 9100 登录成功（`[net] connected to 192.168.81.130:9100` → `login result = accepted`）。
2. **推流鉴权仍落在常驻实例**：nginx 的 `on_publish` 指向 `127.0.0.1:8081`（systemd 那份），
   所以 IDE 实例的“直播广场”会看不到正在推的流——这是预期现象，不是 bug。
   要在 IDE 实例上验证直播列表，用现成脚本把回调切到 8181（改完自动 `nginx -t` + reload）：

   ```bash
   cd ~/videopro
   ./deploy/switch-live-auth.sh 8181    # 指向 IDE 实例
   # ……验完切回来
   ./deploy/switch-live-auth.sh 8081
   ```

   切完可以这样确认归属（推一路流，两个实例各查一次 `C2S_LIVE_LIST`）：
   切到 8181 时 `9100 total=1`、`9000 total=0`；切回 8081 时反过来。
   **必须切回 8081**：否则关掉 IDE 后，nginx 的回调连不上 8181，nginx-rtmp 按失败处理直接拒绝推流。

两个现成脚本（已随源码同步到 `~/videopro/`）：

```bash
./build.sh              # 命令行构建，固定用 /usr/lib/qt5/bin/qmake
./debug.sh              # 停常驻服务 → 前台跑 → 退出时自动恢复（会问一次 sudo 密码）
./debug.sh --keep-port  # 不动常驻服务，用 9100/8181 并行跑
```

**③ `pkill videopro` 之后服务不会自愈**

`pkill` 发的是 SIGTERM，进程退出码 0，systemd 的 `Restart=on-failure` 认为"正常结束"，不会拉起。
要恢复得手动 `systemctl start mediaserver`（或 `systemctl restart`）。
另外 `pkill -f videopro` 会连自己那条 ssh 命令行一起匹配掉，用 `pkill -x videopro` 或按 PID 杀。

**④ 起完实例先看它到底占的是哪个端口**

`sudo systemctl stop` 失败（比如没给密码）时，IDE 实例会绑不上端口但你看不出来。
用 `ss -lntp | grep :9000` 确认 owner 是 systemd 的那个 PID 还是你手起的 PID：

```bash
ss -lntp | grep :9000                       # 看 pid
systemctl show -p MainPID --value mediaserver  # 与上一个 pid 相同 → 还是常驻服务在占
```

两者相同说明常驻服务没停掉，IDE 那份根本没跑起来（日志里会有 `address is already in use`）。

## 9. 换 IP 时改哪里

只改一处：`~/videopro/config.ini` 的 `media/publicBase`，然后重启 mediaserver。
数据库里存的是相对路径（`/hls/1/index.m3u8`），不需要 UPDATE 全表。

## 10. 电视频道（服务端拉流）

电视页的频道不是本地切片，而是**由服务器回源拉流**后转发给客户端：

```
客户端  http://192.168.81.130/tv/cztv001/index.m3u8
           │
           ▼
     本机 nginx  /tv/cztv001/  ──反代──▶  https://ali-m-l.cztv.com/channels/lantian/channel001/
```

客户端不直连外网，源站只看到服务器。

### 10.1 文件

| 文件 | 作用 |
| --- | --- |
| `MediaServer/deploy/tv-channels.conf` | 10 个频道的 `location`，安装到 `/usr/local/nginx/conf/` |
| `MediaServer/deploy/tv-proxy-common.inc` | 公共反代参数（SNI、Host、关缓冲） |
| `MediaServer/db/seed_tv.sql` | 10 条 `category='tv'` 记录，`hls_url` 存 `/tv/cztvNNN/index.m3u8` |

### 10.2 一键部署（宿主机执行）

```bash
bash MediaServer/deploy/apply-tv-channels.sh
```

脚本会：上传文件 → 安装 nginx 片段并在 `nginx.conf` 的 server 块里插 `include`（先备份，校验失败自动回滚）→ 导入 SQL → 逐个频道 curl 验证。

### 10.3 频道与源站对应

| 频道 | 路径 | 源站 channel |
| --- | --- | --- |
| 浙江卫视 | `/tv/cztv001/` | channel001 |
| 浙江钱江都市 | `/tv/cztv002/` | channel002 |
| 浙江经济生活 | `/tv/cztv003/` | channel003 |
| 浙江教科影视 | `/tv/cztv004/` | channel004 |
| 浙江民生休闲 | `/tv/cztv006/` | channel006 |
| 浙江新闻 | `/tv/cztv007/` | channel007 |
| 浙江少儿 | `/tv/cztv008/` | channel008 |
| 浙江国际 | `/tv/cztv010/` | channel010 |
| 浙江好易购 | `/tv/cztv011/` | channel011 |
| 浙江之江纪录 | `/tv/cztv012/` | channel012 |

### 10.4 为什么不直接用源文档里的地址

`E:/XiaoeTongSources/电视点播/url.txt` 里 75 条地址实测**全部失效**：70 条连接超时、3 条 502、2 条 403（央视的 `111.40.196.9` 属运营商内网 CDN，公网不可达）。
所以改用浙江广电 `ali-m-l.cztv.com` 的 lantian 频道，10 个全部返回合法直播 m3u8，且分片是相对路径，前缀反代可原样转发。

### 10.5 想换源/加频道

1. 在 `tv-channels.conf` 里复制一个 `location`，把 `proxy_pass` 换成新源站目录；
2. 改 `tv-proxy-common.inc` 里的 `proxy_set_header Host`（不同源站域名不同）；
3. `seed_tv.sql` 加一行，`hls_url` 用 `/tv/<新前缀>/index.m3u8`；
4. 重跑部署脚本。

## 11. 开机自动配网（必看：VM 曾"有 sshd 但没 IP"）

**现象**：虚拟机开机后 `ping 192.168.81.130` 不通、SSH 连不上，但登录桌面看进程，`NetworkManager`、`sshd` 都在跑，`nmcli device status` 里所有网卡都是 `unmanaged`，只能手工 `sudo dhclient ens33` 才通。

**根因（两个叠加）**：

1. **NM 全局网络被关掉了**：`nmcli networking` 返回 `disabled`。此时 NM 把所有设备判为 *strictly unmanaged*，开机不会激活任何连接。
2. `/usr/lib/NetworkManager/conf.d/10-globally-managed-devices.conf` 里的
   `unmanaged-devices=*,except:type:wifi,except:type:gsm,except:type:cdma`
   把**以太网排除在管理范围之外**，即使全局网络开着，ens33 也不会被接管。

**修复（已做，重启验证通过）**：

```bash
# 1) 让 NM 也管理以太网
sudo sed -i 's|^unmanaged-devices=.*|unmanaged-devices=*,except:type:wifi,except:type:gsm,except:type:cdma,except:type:ethernet|' \
  /usr/lib/NetworkManager/conf.d/10-globally-managed-devices.conf

# 2) 打开 NM 全局网络（会写进 /var/lib/NetworkManager/NetworkManager.state）
sudo nmcli networking on

# 3) 重启 NM，确认 ens33 变成 connected 且拿到 IP
sudo systemctl restart NetworkManager
nmcli device status
```

**验证**：直接 `reboot`，不执行任何手工命令，约 20 秒后宿主机 `ssh xiaobai@192.168.81.130` 可直连即算成功。

**排错顺序**（下次再遇到同样症状照这个走）：

```bash
nmcli networking            # 先看是不是 disabled ← 最常见
nmcli device status         # 看设备是否 unmanaged
cat /usr/lib/NetworkManager/conf.d/10-globally-managed-devices.conf
sudo journalctl -u NetworkManager -n 50 | grep -i 'unmanaged\|strictly'
```

> 注意：`NetworkManager --print-config` 里可能看不到 `[keyfile]` 段，别拿它判断——直接看上面那个 conf 文件内容。
> 另外 `/run/NetworkManager/conf.d/` 下可能有同名空文件，会覆盖 `/usr/lib` 的一份，排查时一并看。
