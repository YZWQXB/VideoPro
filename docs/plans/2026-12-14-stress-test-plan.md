# VideoPro 压力测试方案（草案 v1）

> 状态：**待确认，未执行**。确认前不对任何环境发起压测，也不对生产环境做任何测试。
> 依据：`docs/perf-report.md`（2026-11-29 实测数据，commit `794d49b`）、`tools/loadtest.py`、`shared/protocol/protocol.h`
> 编写：2026-12-14

---

## 0. 先对齐三处与模板不一致的地方

你给的模板是通用 HTTP 电商场景，和本项目对不上，方案按实际改：

| 模板项 | 实际情况 | 处理方式 |
| --- | --- | --- |
| 技术栈 | Qt 5.15 C++ 服务端（**单线程事件循环**）+ 自定义二进制 TCP（9000）+ MySQL 8 + nginx（HLS）+ nginx-rtmp（1935）+ WS（8082） | 按此写，不假设 Spring/JVM |
| 核心接口 | 没有"提交订单"。写操作是：收藏切换、观看上报、上传 | 映射成真实命令号（见 §2） |
| 中间件 | 无 Redis/Kafka/MQ，无 JVM | "JVM 指标"替换为 **C++/Qt 运行时指标**（§5） |
| 压测工具 | `wrk` 只支持 HTTP，压不了这套私有协议 | 选 **k6（`k6/net` TCP）**，并复用已有 `tools/loadtest.py` |

**一条硬约束先摆出来**：上一轮实测显示，服务端是**单线程 + 单个 MySQL 连接**，任何一次慢查询或一次 pbkdf2 计算都会让所有连接排队。这决定了"2000 QPS"不可能对所有接口成立（见 §1.3）。

---

## 1. 压测目标与验收指标

### 1.1 分层目标（不搞一个数字包打天下）

| 场景 | 并发口径 | QPS 目标 | P95 | P99 | 错误率 | 依据 |
| --- | --- | --- | --- | --- | --- | --- |
| **A. 轻请求**（心跳 0x0004 / 直播列表 0x0050） | 200 长连接 | **≥ 2000** | ≤ 150ms | ≤ 300ms | 0% | 实测 256 并发 6849 RPS、P99 108ms，目标留 3 倍余量 |
| **B. 业务读**（视频列表 0x0010 / 详情 0x0011 / 收藏 0x0021 / 历史 0x0031） | 64 长连接 | **≥ 200** | ≤ 500ms | ≤ 1000ms | ≤ 0.1% | 实测 64 并发 ~215 RPS、P95 472ms，贴合现能力 |
| **C. 登录**（0x0002） | 8 长连接 | **≥ 40** | ≤ 400ms | ≤ 800ms | ≤ 0.1% | pbkdf2 是 CPU 密集，实测 45 RPS 已近上限 |
| **D. 混合业务**（浏览为主，登录 ≤5%，写 ≤10%） | 128 长连接 | **≥ 250** | ≤ 800ms | ≤ 1500ms | ≤ 0.5% | 实测 16 并发 280 RPS、P95 111ms；256 并发塌到 167 RPS |

### 1.2 资源阈值（任一越线即判不通过）

| 指标 | 阈值 | 采集方式 |
| --- | --- | --- |
| 进程 CPU | 单核 ≤ 85%（4 vCPU 机器进程总量 ≤ 340%） | `pidstat -p <pid> 1` |
| 内存 RSS | 峰值 ≤ 512MB；稳定性测试 1 小时内增长 ≤ 10% | `/proc/<pid>/statm` 0.5s 采样 |
| 文件描述符 | ≤ 上限的 80%（先 `ulimit -n 65535`，即 ≤ 52000） | `ls /proc/<pid>/fd \| wc -l` |
| 线程数 | ≤ 64（单线程模型，异常增长说明泄漏） | `/proc/<pid>/status` |
| MySQL 连接数 | ≤ `max_connections` 的 60%（151 → ≤ 90） | `SHOW STATUS LIKE 'Threads_connected'` |
| MySQL 慢查询 | `> 100ms` 的 SQL 占比 ≤ 1% | 慢日志 + `long_query_time=0.1` |
| 事件循环延迟 | 定时器漂移 ≤ 50ms | 服务端内置 1s 定时器实测 drift |
| 网络 | 无持续重传（`netstat -s` 的 retrans 不持续增长） | 压测前后对比 |

### 1.3 关于"500 并发 / 2000 QPS"的明确结论

- **500 并发 × 轻请求**：可行。实测 512 并发仍 0 错误（RPS 4793、P99 389ms），1024 才撞 fd 上限。
- **2000 QPS × 轻请求**：可行且有 3 倍余量。
- **2000 QPS × 业务读 / 混合**：**当前架构做不到**。实测混合在 256 并发时只有 167 RPS、P99 1.9s。要达标必须改造：DB 连接池、多线程/多进程 worker、列表结果缓存、分页查询优化。
- 因此本方案验收按**分场景目标**执行；若你坚持"全局 2000 QPS"，请把它登记为"改造后目标"，本次压测只输出差距报告，不作为验收失败。

---

## 2. 被测接口清单（真实命令号）

协议：`6 字节头（2B 长度 + 4B 命令，大端）+ JSON body`，TCP 9000。

| 方法/命令 | 命令号 | 鉴权 | 请求体 | 说明 |
| --- | --- | --- | --- | --- |
| C2S_LOGIN | 0x0002 | 无（`phone` + `authKey`） | `{"phone","authKey"}` | `authKey = sha256("phone:password")`，服务端 pbkdf2 校验 |
| C2S_HEARTBEAT | 0x0004 | token | `{}` | 会话保活，走 token 缓存 |
| C2S_VIDEO_LIST | 0x0010 | 可选 | `{"page","size","category"}` | 2 次 SQL（COUNT + LIMIT） |
| C2S_VIDEO_DETAIL | 0x0011 | 可选 | `{"id"}` | 1 次 SQL |
| C2S_FAV_LIST | 0x0021 | token | `{"page","size"}` | JOIN + COUNT |
| C2S_HISTORY_LIST | 0x0031 | token | `{"page","size"}` | JOIN + COUNT |
| C2S_LIVE_LIST | 0x0050 | 可选 | `{}` | 内存房间表 + user 全表扫描 |
| C2S_FAV_TOGGLE | 0x0020 | token | `{"vid"}` | **写**：收藏/取消 |
| C2S_VIEW_REPORT | 0x0046 | token | `{"vid"}` | **写**：观看数 +1（5 分钟去重） |
| C2S_UPLOAD_INIT/CHUNK/FINISH | 0x0040/41/42 | token | 见 `docs/protocol.md` | **写**：二进制分片，压力另计 |
| C2S_PUSH_TICKET | 0x0005 | token | `{}` | 换一次性推流凭证 |

> 不含：RTMP 推流（1935）、HLS 拉流（443）、WS 直播推送（8082）。这三条链路有独立瓶颈（已知 RTMPS 经 stunnel 吞吐异常），需要单独设计，见 §8 待确认项 Q5。

---

## 3. 场景设计（并发 / 时长 / ramp-up / 观察点）

统一前置：每档开始前建立连接并完成登录（token 复用），**预热 30 秒不计入统计**；服务端与压测端分机。

### 3.1 S1 基准测试（Baseline）

| 项 | 参数 |
| --- | --- |
| 目的 | 单请求真实成本，作为后续一切对比的基线 |
| 并发 | 1 长连接 / 每接口 |
| 时长 | 3 分钟/接口 |
| ramp-up | 立即（1 连接） |
| 观察点 | P50 是否与实测一致（心跳 ~1.7ms、列表 ~4.5ms、登录 ~22ms）；错误率必须为 0 |

### 3.2 S2 阶梯加压（Step Ramp）

| 项 | 参数 |
| --- | --- |
| 目的 | 找拐点：RPS 开始不增而延迟上升的位置 |
| 档位 | 16 → 32 → 64 → 128 → 256 → 512（轻请求可加到 1024 观察 fd 撞顶） |
| 每档时长 | 3 分钟（含 30s 预热） |
| 档间 | 回落到 0，静置 30 秒，等队列清空 |
| ramp-up | 线性 60 秒到位：256 并发 = 每秒 +4 连接，**不要瞬时打满**（避免 SYN 洪峰误判） |
| 观察点 | 每档的 RPS 曲线是否出现"并发↑ RPS↓"；P95 是否线性增长（队列化标志）；CPU 是否达 85% |

### 3.3 S3 峰值测试（Peak）

| 项 | 参数 |
| --- | --- |
| 目的 | 验证目标并发下的稳定性 |
| 并发 | A: 200、B: 64、C: 8、D: 128（= 各场景验收并发） |
| 时长 | 10 分钟 |
| ramp-up | 线性 2 分钟 |
| 观察点 | P95/P99 是否守住 §1.1；错误率；RSS 是否稳定；DB 连接数是否逼近上限 |

### 3.4 S4 稳定性测试（Soak）

| 项 | 参数 |
| --- | --- |
| 目的 | 抓内存泄漏、fd 泄漏、token 缓存过期抖动、长连接老化 |
| 并发 | 峰值的 70%（A:140 / D:90） |
| 时长 | **2 小时** |
| ramp-up | 线性 3 分钟 |
| 观察点 | RSS 是否单调上涨（重点）；fd 数是否缓慢爬升；每 60 秒 token 缓存过期瞬间的 P99 毛刺；错误率是否随时间恶化 |

### 3.5 S5 恢复测试（Recovery）

| 项 | 参数 |
| --- | --- |
| 目的 | 高负载后能否回到基线（队列是否排空、连接是否泄漏） |
| 步骤 | S3 峰值跑 3 分钟 → 立即降到 1 并发 → 观察 5 分钟 |
| 观察点 | 5 分钟内 P95 回到基线 ±20%；RSS 回落；无残留 ESTABLISHED 连接堆积 |

### 3.6 执行顺序

```
S1 基准 → S2 阶梯（找拐点，据此校验收发并发是否合理） → S3 峰值 → S5 恢复 → S4 稳定性
```

> S2 结果若与 §1.1 目标差距过大，**先停下讨论**，不要硬跑 S4（避免用 2 小时验证一个已知不达标的配置）。

---

## 4. 环境与数据准备

| 项 | 要求 |
| --- | --- |
| 服务端 | 独立虚机（当前 4 vCPU / 3.8GB），与压测端分离；压测前打快照 |
| 数据库 | 独立 schema `videopro_bench`，从生产 dump 结构 + 脱敏数据导入 |
| 数据量级 | 默认 1 万用户 / 1 万视频 / 10 万观看历史（覆盖"分页深翻"与 JOIN 成本） |
| 媒体文件 | 封面、HLS 切片用占位小文件（1KB），避免磁盘/带宽干扰 API 压测 |
| 系统参数 | `ulimit -n 65535`；`net.ipv4.tcp_tw_reuse=1`；MySQL `max_connections=500`（压测环境） |
| 时间同步 | NTP 对齐，延迟统计依赖客户端本地时钟 |

---

## 5. 监控指标

### 5.1 应用层（压测工具侧，最重要）

- RPS（完成请求数 / 实际耗时，**不按计划时长**）
- P50 / P95 / P99 / max（**平均值没有意义**）
- 错误分布：按 S2C 返回 `code` 分类（超时 / 业务失败 / 连接断开）
- 连接建立成功率、连接复用率
- 事件循环延迟：服务端每秒定时器实测漂移（>50ms 说明主线程被阻塞）

### 5.2 进程层（C++/Qt，替代模板里的 JVM）

| 指标 | 命令 | 关注点 |
| --- | --- | --- |
| CPU（分核） | `top -H -p <pid>` | 是否单核 100%、其余空闲 → 单线程饱和 |
| 内存 RSS | `pidstat -r -p <pid> 1` | 稳定性测试是否单调上涨 |
| 线程数 / fd 数 | `ls /proc/<pid>/task \| wc -l`、`ls /proc/<pid>/fd \| wc -l` | fd 泄漏、线程泄漏 |
| 上下文切换 | `pidstat -w -p <pid> 1` | 非自愿切换高 → CPU 争抢 |
| 堆/分配 | `valgrind --tool=massif`（仅短时）或 Qt `QT_MESSAGE_PATTERN` 打点 | 定位 QImage/ffmpeg buffer 泄漏 |

### 5.3 数据库

`SHOW GLOBAL STATUS`：`Questions`、`Threads_connected`、`Threads_running`、`Innodb_buffer_pool_read_requests/hit`、`Created_tmp_disk_tables`、`Table_locks_waited`
`SHOW ENGINE INNODB STATUS`：锁等待、死锁
慢查询日志：`long_query_time=0.1`，压测期间必须开启

### 5.4 中间件

- nginx：`stub_status`（active/reading/writing/waiting）、5xx 计数
- nginx-rtmp：当前推流数、`on_publish` 回调耗时
- 本方案不压 RTMPS/stunnel；若后续要压，需单独观测 stunnel 连接数与转发字节数

---

## 6. 瓶颈定位思路（判断顺序，不要乱猜）

### 6.1 决策树

```
延迟高 / RPS 上不去
│
├─ ① 进程 CPU 单核 ~100%，其他核空闲？
│    └─ 是 → 单线程事件循环 CPU 饱和
│        · perf top -p <pid> 看热点（pbkdf2 / JSON 解析 / SQL 拼装）
│        · 对照接口：登录（pbkdf2）最容易打满
│
├─ ② CPU 不高（<60%）但 RPS 卡住、延迟随并发线性涨？
│    └─ 是 → 队列化：等 I/O（本项目 = 等 MySQL 单连接）
│        · 看 MySQL Questions 是否 ≈ RPS × 每请求 SQL 数
│        · SHOW PROCESSLIST 是否有大量 Sleep/Query 排队
│        · 判定：单连接串行 → 连接池缺失
│
├─ ③ 连接建立失败 / accept 超时？
│    └─ ss -lnt 看 Recv-Q 是否堆积；fd 是否贴上限；backlog 是否过小
│
├─ ④ 内存持续上涨？
│    └─ RSS 曲线单调 → 泄漏（重点查 QImage、ffmpeg AVPacket、上传 buffer）
│        → 伴随 swap 使用 → 抖动会让 P99 爆炸
│
├─ ⑤ 单条 SQL 慢？
│    └─ 慢日志 → EXPLAIN：type=ALL（全表）/ rows 过大 / Using filesort / Using temporary
│        · 已知风险点：视频列表 COUNT(*)、直播列表对 user 全表扫描
│
└─ ⑥ 网络？
     └─ netstat -s 重传增长 / 带宽打满（上传压测时）
```

### 6.2 排查顺序（固定，避免同时改多个变量）

1. **先看工具侧**：是否压测端成为瓶颈（客户端 CPU、fd、Python GIL）——用 `top` 看压测进程
2. **再看服务端 CPU 分核**：区分"算不动"和"等得久"
3. **再看 DB**：Questions 增速、慢日志、连接数
4. **最后看内存/fd**：只有长时测试才需要
5. 每次只改一个变量，改完重跑同一档位对比

### 6.3 已知结论（不用重复验证）

- 瓶颈一：**每请求查库校验 token** → 已用会话缓存优化，心跳 726 → 6165 RPS（8.5×）
- 瓶颈二：**单连接 MySQL + 单线程** → 业务读并发上不去，需架构改造
- 硬限制：**fd 1024** → 1024 并发即 0.01% 超时

---

## 7. 压测脚本（k6，`k6/net` TCP）

> 为什么不用 wrk：只支持 HTTP。为什么不用 JMeter：TCP Sampler 要写自定义帧编解码，成本高于 k6。
> 主工具仍是 `tools/loadtest.py`（已协议感知、能读 `/proc` 采 CPU/RSS）；k6 用于**分布式加压**和 CI 回归。

### 7.1 帧编解码（k6）

```javascript
// frame.js —— 6 字节头：2B 长度 + 4B 命令（大端），body 为 JSON
export function packFrame(cmd, obj) {
  const body = new Uint8Array(encodeURIComponent(JSON.stringify(obj))
    .replace(/%([0-9A-F]{2})/g, (_, p) => String.fromCharCode(parseInt(p, 16)))
    .split('').map(c => c.charCodeAt(0)));
  const len = body.length + 2;           // 长度字段含命令字本身
  const buf = new ArrayBuffer(6 + body.length);
  const dv = new DataView(buf);
  dv.setUint16(0, len);
  dv.setUint32(2, cmd);
  new Uint8Array(buf, 6).set(body);
  return buf;
}

// 读一帧：需按需累积，k6 的 socket.on('data') 可能半包
export function makeReader(onFrame) {
  let cache = new Uint8Array(0);
  return (data) => {
    const chunk = new Uint8Array(data);
    const merged = new Uint8Array(cache.length + chunk.length);
    merged.set(cache); merged.set(chunk, cache.length);
    cache = merged;
    while (cache.length >= 6) {
      const dv = new DataView(cache.buffer);
      const len = dv.getUint16(0);
      const total = 2 + len;                // 头里 len 已含命令字
      if (cache.length < total) break;
      const cmd = dv.getUint32(2);
      const body = JSON.parse(new TextDecoder().decode(cache.slice(6, total)));
      onFrame(cmd, body);
      cache = cache.slice(total);
    }
  };
}
```

### 7.2 场景脚本（阶梯 + 阈值）

```javascript
// stress.js
import { check, sleep } from 'k6';
import net from 'k6/net';
import { packFrame, makeReader } from './frame.js';

const client = new net.Socket();
client.connect('192.168.81.130:9000');          // 白名单校验见 §8

export const options = {
  scenarios: {
    step: {
      executor: 'ramping-vus',
      startVUs: 0,
      stages: [
        { duration: '1m', target: 16 },
        { duration: '2m', target: 16 },
        { duration: '1m', target: 64 },
        { duration: '2m', target: 64 },
        { duration: '1m', target: 128 },
        { duration: '2m', target: 128 },
        { duration: '1m', target: 256 },
        { duration: '2m', target: 256 },
        { duration: '30s', target: 0 },
      ],
    },
  },
  thresholds: {
    http_req_failed: ['rate<0.001'],              // 占位，实际用自定义 Counter
    checks: ['rate>0.999'],
    'trend_p95_ms': ['p(95)<500'],
  },
};

const C2S_LOGIN = 0x0002, C2S_VIDEO_LIST = 0x0010;
let token = '';

client.on('connect', () => {
  const authKey = __ENV.AUTH_KEY;
  client.write(packFrame(C2S_LOGIN, { phone: __ENV.PHONE, authKey }));
});

const read = makeReader((cmd, body) => {
  if (cmd === (0x8000 | C2S_LOGIN)) token = body.token || '';
});

client.on('data', (d) => read(d));

export default function () {
  if (!token) { sleep(0.1); return; }
  const t0 = Date.now();
  client.write(packFrame(C2S_VIDEO_LIST, { page: 1, size: 20, token }));
  sleep(0.05);                                    // 模拟用户浏览间隔
  if (Date.now() - t0 > 500) { /* 记慢请求 */ }
}
```

### 7.3 关键参数说明

| 参数 | 含义 | 建议值 |
| --- | --- | --- |
| `startVUs` / `target` | VU 数 = 长连接数 | 与 §3 档位一致 |
| `AUTH_KEY` | `sha256("phone:password")` 十六进制 | 压测账号固定 |
| `sleep(0.05)` | 请求间隔（think time） | 0.05s ≈ 单连接 20 QPS；**去掉它才是纯吞吐**（要分开跑） |
| `--out json=result.json` | 原始结果 | 每档单独存 |
| `k6 run --vus N --duration 3m` | 定并发定长（用于 S1/S3） | — |

> 精确延迟分位建议以 `tools/loadtest.py --json` 的结果为准（k6 的 Trend 在高并发下分位精度有限）。

---

## 8. 风险控制（必须先落地再开压）

### 8.1 环境隔离

- 只允许内网地址：脚本内置白名单 `127.0.0.1`、`192.168.81.130`，**非白名单直接 `exit(2)`**
- 独立 schema `videopro_bench` + 独立 media 目录，压测产生的 token / 上传产物压完清理
- 压测前 `virsh snapshot-create`（或 VM 快照），记录快照名

### 8.2 数据隔离

- 压测账号段：`13900001000 ~ 13900099999`，与真实账号不重叠
- 写接口（收藏/观看上报）只操作压测造的视频 ID（`bench_` 前缀标题）
- 数据库导入用 dump 副本，**不连生产库**

### 8.3 限流与保护

| 层 | 措施 | 压测环境 | 生产 |
| --- | --- | --- | --- |
| nginx | `limit_req` / `limit_conn` | 关闭（否则测不到服务端） | 保持开启 |
| 服务端 | 单 IP 最大连接数（现有配置确认值） | 按需放宽 | 保持 |
| 客户端 | 最大并发上限硬编码 1024 | 生效 | — |

### 8.4 禁止压生产

- 生产域名/IP 写入脚本黑名单，命中即拒绝运行
- 压测申请单需注明：目标环境、时间窗、回滚人
- 生产只做**只读单请求**冒烟（≤1 QPS），不做任何加压

### 8.5 异常中止条件（任一命中立即停压并降并发到 0）

| 条件 | 阈值 |
| --- | --- |
| 错误率 | > 2% 连续 30 秒 |
| P99 | > 3s 连续 60 秒 |
| 进程 CPU | > 95% 连续 60 秒 |
| MySQL 连接数 | > 85% `max_connections` |
| fd 使用 | > 90% `ulimit -n` |
| 服务端无响应 | 健康检查连续 10 秒失败 |
| 服务端进程退出/OOM | 立即 |

### 8.6 回滚

1. 停压（工具侧 CTRL-C，确认并发归零）
2. `systemctl restart mediaserver`，确认监听恢复与健康检查通过
3. DB 异常 → 从压测前 dump 恢复 schema
4. 快照回滚（环境被污染时）
5. 清理压测账号 token、上传临时文件

---

## 9. 待确认项（请在确认时回答，我会据此改方案）

| # | 问题 | 影响 |
| --- | --- | --- |
| Q1 | "500 并发"是**长连接数**还是**每秒请求数**？ | 决定压测工具配置与 §1.1 口径 |
| Q2 | "2000 QPS"针对哪个接口或什么混合比例？ | 决定验收是否可达（见 §1.3） |
| Q3 | 压测环境是当前这台 4 vCPU/3.8GB 虚机，还是与线上同规格的机器？ | 决定结果能否代表线上 |
| Q4 | 是否允许为达标做架构改造（DB 连接池 / 多线程 worker / 列表缓存）？还是必须当前版本达标？ | 决定"不达标"是缺陷还是设计上限 |
| Q5 | 是否要压直播链路（RTMP 推流、HLS 拉流、WS 推送）？ | 工作量翻倍，且需单独设计（RTMPS 已知不可用） |
| Q6 | 数据量级按 1 万用户/1 万视频/10 万历史，还是按生产实际量级造数？ | 影响 SQL 成本与拐点位置 |
| Q7 | `ulimit -n` 能否调到 65535？ | 不调则 1024 并发即撞墙 |
| Q8 | 验收统计窗口是否包含预热期？是否接受"分场景目标"而非单一 QPS？ | 决定判定口径 |

### 默认假设（若你未回复，按此执行并标注）

- A1：500 并发 = 500 条 TCP 长连接
- A2：2000 QPS 仅针对轻请求（心跳/直播列表）
- A3：压测在现虚机进行，服务端与压测端分机
- A4：只压 API，不含 RTMP/HLS/WS
- A5：数据量级 1 万/1 万/10 万，账号与视频用 `bench_` 前缀隔离
- A6：允许调 `ulimit -n`；不允许为本次压测改架构
- A7：P95/P99 按"预热 30 秒后的统计窗口"计算

---

## 10. 确认清单（勾选后我再开始）

- [ ] 我已确认 §1.1 的分场景指标（或给出修改）
- [ ] 我已回答 §9 的 Q1–Q8（或同意默认假设 A1–A7）
- [ ] 我已确认压测环境地址与时间窗：`____________`
- [ ] 我确认服务端与压测端分机，且已打快照
- [ ] 我确认不会对生产环境加压
- [ ] 我确认中止条件与回滚方案
- [ ] 允许开始执行压测（日期时间：`____________`）

---

## 11. 交付物

1. `docs/perf-report-2026-12.md`：每档原始数据（RPS/分位/错误/CPU/RSS/fd）
2. 拐点分析：并发-RPS 曲线、并发-P99 曲线各一张
3. 瓶颈结论：按 §6 决策树给出判定依据（不是"感觉卡"）
4. 改造建议清单：按收益/成本排序（连接池 > 列表缓存 > 多线程 worker > SQL 优化）
5. 原始日志归档：`docs/perf-data/2026-12-*`
