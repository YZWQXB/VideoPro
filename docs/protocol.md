# VideoPro 通信协议

**版本：** 1（2026-11-15）
**适用范围：** VideoPro 客户端（Qt 5.12.11 / Windows）↔ videopro 服务端（Qt 5.15 / Ubuntu）

---

## 1. 分层

| 通道 | 协议 | 承载 | 端口 |
| --- | --- | --- | --- |
| 业务控制 | 自定义 TCP 分帧 + JSON | 账号、列表、收藏、历史、上传分片 | 9000 |
| 媒体分发 | HTTP | HLS 切片、封面 | 80 |
| 直播推流 | RTMP | 推流与拉流 | 1935 |
| 推流鉴权 | HTTP 回调 | nginx `on_publish` → 服务端 | 8081（仅 127.0.0.1） |

## 2. 帧格式

```
+----------------+----------------+---------------------------+
| len (uint32 BE)| cmd (uint16 BE)| body (len-2 字节)          |
+----------------+----------------+---------------------------+
```

- `len = body.size() + 2`，**不包含**自身这 4 字节；
- 上限 2 MiB（要容得下 1 MiB 分片 + JSON 头）；
- `body` 通常是 UTF-8 JSON 对象；**`C2S_UPLOAD_CHUNK` 例外**，见第 5 节；
- 响应码 = 请求码 `| 0x8000`。

实现：`shared/protocol/protocol.{h,cpp}`，两端编译同一份源码。

## 3. 命令码

| 请求 | 响应 | 名称 | 入参 | 出参 |
| --- | --- | --- | --- | --- |
| 0x0001 | 0x8001 | 注册 | `phone, authKey` | `code, uid` |
| 0x0002 | 0x8002 | 登录 | `phone, authKey` | `code, token, uid, nick, expireDays` |
| 0x0003 | 0x8003 | 登出 | `token` | `code` |
| 0x0004 | 0x8004 | 心跳 | `token` | `code, uid, serverTime` |
| 0x0005 | 0x8005 | 换推流凭证 | `token` | `pushStream, pushToken, pushExpireAt, pushUrl` |
| 0x0010 | 0x8010 | 视频列表 | `page, size, keyword?, category?` | `code, page, total, items[]` |
| 0x0011 | 0x8011 | 视频详情 | `vid` | `code, id, title, ...` |
| 0x0020 | 0x8020 | 收藏切换 | `token, vid` | `code, fav` |
| 0x0021 | 0x8021 | 收藏列表 | `token, page, size` | `code, items[]` |
| 0x0030 | 0x8030 | 上报进度 | `token, vid, position` | `code` |
| 0x0031 | 0x8031 | 历史列表 | `token, page, size` | `code, items[]`（带 `position/updatedAt`） |
| 0x0040 | 0x8040 | 上传初始化 | `token, file, size, chunkSize, title, category` | `code, uploadId, chunkTotal, chunkDone` |
| 0x0041 | 0x8041 | 上传分片 | 见第 5 节 | `code, index, chunkDone` |
| 0x0042 | 0x8042 | 上传完成 | `token, uploadId` | `code, vid, status` |
| 0x0050 | 0x8050 | 直播列表 | 无 | `code, total, items[]`（每项含 `status=live, title, author, uid, viewers, hlsUrl, startedAt, live=true`） |
| 0x0051 | 0x8051 | 进入直播间 | `token, name`（流名） | `code, name, viewers`；房间不在播回 1006 |
| 0x0052 | 0x8052 | 离开直播间 | `token, name` | `code, name, viewers`；房间已结束也回成功（viewers=0） |

### `items[]` 结构

```json
{ "id": 1, "title": "城市夜景", "cover": "http://host/cover/1.jpg",
  "category": "rec", "duration": 95, "views": 1287, "author": "用户0001",
  "hlsUrl": "http://host/hls/1/index.m3u8", "createdAt": "2026-11-15 12:00:00",
  "position": 83 }
```

`position` 只在历史列表里出现；直播列表额外带 `live: true`。

## 4. 鉴权

- 口令链路：客户端发 `authKey = SHA-256(phone + ":" + password)` 的 hex；
  服务端用**随机盐 + PBKDF2-HMAC-SHA256（10000 次，32 字节）**落库。
  明文密码既不上网，也不落库。
- 登录成功签发 36 位 token（UUID），有效期 7 天。
- 需要 token 的命令：登出、心跳、收藏、历史、上传、以及所有 `VIDEO_*` 之外的写操作。
- **分片例外**：`C2S_UPLOAD_CHUNK` 若来自已登录的连接，直接复用会话身份，不必每片再带 token。

## 5. 分片帧（唯一的二进制 body）

```
{"uploadId":"...","index":0,"size":1048576}\n<1048576 字节原始数据>
```

- 服务端按**第一个 `\n`** 切分：前半是 JSON 头，后半是二进制；
- `size` 必须与实际字节数一致，否则回 `1001`；
- `index` 必须等于 `chunk_done`（严格连续）；重复的 `index < chunk_done` 视为幂等，回 `code:0`；
- 服务端路由对这条命令**跳过整体 JSON 校验**（`core/router.cpp` 里有显式分支）。

## 5.5 一次性推流凭证

登录成功会顺带下发一张**一次性**推流凭证（`pushStream / pushToken / pushExpireAt / pushUrl`），
推流成功后立即作废；再播前调用 `C2S_PUSH_TICKET` 换新的。

- 推流地址：`rtmps://<host>:1936/live/<pushStream>__<pushToken>`（TLS 由 stunnel 终结后转发到本机 1935）
- 为什么 token 嵌在流名里而不是 `?token=`：本机 nginx-rtmp **不转发客户端 args**，回调里拿不到 query
- `on_publish` 校验顺序：流名格式 → 记录存在 → 未使用 → 未过期 → token 匹配 → 原子置 `used=1`
- 任一条不满足返回 403，nginx 断开推流；`on_publish_done` 只做房间下线，不校验凭证

## 6. 错误码

| 码 | 含义 | 客户端文案 |
| --- | --- | --- |
| 0 | 成功 | — |
| 1001 | 参数错误 | 请求参数有误 |
| 1002 | 手机号已注册 | 该手机号已注册 |
| 1003 | 账号或密码错误 | 账号或密码错误 |
| 1004 | token 失效 | 登录已过期，请重新登录 |
| 1005 | 服务端内部错误 | 服务异常（1005），请稍后重试 |
| 1006 | 内容不存在 | 内容不存在或已下架 |
| 1007 | 上传状态异常 | 上传状态异常，请重新上传 |

## 7. 版本演进规则

1. **只加不改**：新增命令用新的 cmd 值，不改已有语义；
2. 要改字段就加带后缀的新字段（如 `titleV2`），旧字段保留一个版本；
3. `shared/protocol/protocol.cpp` 改动必须两端同时重编——它是唯一硬契约。


---

## 直播状态推送（WebSocket，端口 8082）

轮询只能"隔一会儿看一眼"，所以直播的开播/下播/人数变化额外走一条 WebSocket 长连接。
服务端用 QtWebSockets（`QWebSocketServer`）；早前为规避离线环境手写过一版 RFC6455 子集，
已通过标准库交叉验证后替换为标准模块，代码量从约 300 行降到约 110 行。

- 地址：`ws://<host>:8082/ws/live?token=<token>`（握手期查 `session_token` 校验，失败以 1008 关闭）
- 帧格式：文本帧，内容为 JSON

| 事件 | 时机 | 字段 |
| --- | --- | --- |
| `snapshot` | 连接建立后立即发送 | `items[]`：`name, uid, title, author, viewers, status, hlsUrl` |
| `live_started` | 有人开播 | `name, uid, title, author, viewers, hlsUrl` |
| `live_stopped` | 有人下播 | `name` |
| `viewers` | 观众进出房间 | `name, viewers` |

示例：

```json
{"event":"live_started","name":"u19_videopro-live-2026","uid":19,
 "title":"用户4877的直播间","author":"用户4877","viewers":0,
 "hlsUrl":"http://192.168.81.130/live-hls/u19_videopro-live-2026.m3u8"}
```

客户端断线后每 5 秒重连；重连成功会重新收到 `snapshot`，因此不必自己补状态。
`C2S_LIVE_LIST` 保留为兜底（WebSocket 断开时客户端每 10 秒轮询一次）。
