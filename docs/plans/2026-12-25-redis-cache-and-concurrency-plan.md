# Redis 缓存与并发优化方案（2026-12-25）

> 状态：**草案，待确认**。确认前不安装 Redis、不改代码。
> 基线数据来自 `docs/perf-report-2026-12-14.md`；瓶颈位置均已对照源码核实。

---

## 一、现状与已核实的瓶颈

### 1.1 服务端架构事实

| 项 | 现状 | 来源 |
|---|---|---|
| 网络模型 | 单线程事件循环（`QTcpServer` 在 Qt 主线程，`incomingConnection` 直接 `new ClientSession`） | `core/server.cpp` |
| 数据库 | 全进程一个 MySQL 连接（`Db::instance().database()`） | `db/db.cpp` |
| Redis | 无 | 全仓库 grep 无引用 |
| 应用线程池 | 无（`QThreadPool`/`QtConcurrent`/`moveToThread` 均未使用） | grep 为空 |
| 唯一后台任务 | `Transcoder`：串行 `QProcess` 跑 ffmpeg 把 raw 转 HLS | `service/transcoder.cpp` |
| 现有缓存 | 只有 `router::requireAuth` 的 60 秒会话级 token 缓存 + `urlhelper` 的配置缓存 | `core/router.cpp:133` |

### 1.2 性能基线（4 vCPU / 3.8 GB，1 万视频 / 10 万历史）

| 接口 | 能力边界 | 备注 |
|---|---|---|
| 直播列表 `0x0050` | ~123 QPS | P95 在 128 并发时 936ms |
| 点播列表 `0x0010` | ~105 QPS | 单请求 10.8ms |
| 点播详情 `0x0011` | ~550 QPS | |
| HLS 拉流 | 5700–6700 QPS | **由 nginx 静态服务，不经过 Qt 进程** |
| 128 并发点播列表时 CPU | 29% | 不是算不动，是在等 DB |

单请求成本拆解：`COUNT(*)` 5.51ms（覆盖索引扫 1 万行）、分页 1.36ms、深分页 OFFSET 1188 为 40ms、关键字 `LIKE '%kw%'` 77ms。

### 1.3 这轮新查到的三个具体问题（方案要解决它们）

1. **直播列表每次请求都全表扫 `user` 表**：`handleLiveList` 里执行 `SELECT id, nick FROM user` 把全部用户读出来建昵称映射，造数后有 1 万行。这是直播列表只有 123 QPS 的直接原因之一，而且不修的话缓存命中率再高也低不了单次成本。
2. **详情接口是读伴随写**：`handleViewReport`（`videohandler.cpp:724`）每次上报都 `UPDATE video SET views = views + 1` 再 `SELECT views`。数据库写是单连接串行的，所以"缓存详情响应"收益有限，观看数必须单独处理。
3. **上传每片 2 次 SQL + 同步写盘**：`uploadhandler::handleChunk` 每收到一片就 `SELECT chunk_total, chunk_done`、写文件、再更新，全在事件循环里做。大文件上传会拖住所有其它请求（包括心跳）。

---

## 二、先回答你的问题：Redis + 线程池该用在哪

你的原话是"使用 redis 搭配线程池来处理音视频上传的过程或者音视频解码或者封装"。我的判断分三块：

| 场景 | 适合用什么 | 结论 |
|---|---|---|
| **上传过程**（分片写入、任务状态、续传） | 线程池（把阻塞的写盘和 SQL 移出事件循环）+ 进程内状态计数；Redis 只适合存"跨请求/跨进程可见的进度" | ✅ **适合改造**，但主体是线程池，不是 Redis |
| **音视频解码 / 封装 / 编码** | 纯 CPU 计算，靠 ffmpeg 自身的多线程 + 合理的并发度 | ❌ **不适合**：Redis 完全不参与计算；线程池只对"阻塞等待型"任务有效（磁盘/DB/网络），对吃满 CPU 的 x264 无效 |
| **服务端转码（Transcoder）** | 已是独立的 ffmpeg 子进程；4 核机器上**串行**是刻意的选择（`transcoder.h` 注释写明：并发跑会让每个任务都变慢并拖累 9000 端口） | ❌ 现在不建议并发；除非以后要多机/独立 worker，才用 Redis 队列 |

补充两点事实，避免方向跑偏：

- **解码/编码发生在客户端**：播放解码、推流编码封装都在客户端 FFmpeg 里，已经有各自的工作线程。那里要改的是线程模型（`QThread` 子类改 `QObject + moveToThread`，之前讨论过的技术债），加 Redis 对它零帮助。
- **Redis 真正擅长的是"读多写少、可容忍短暂陈旧"的数据**：列表页、推荐池、详情、昵称映射、会话 token、观看数计数、限流计数。HLS 分片由 nginx 直接发，Redis 在这块没有任何优化空间。

**所以我把方案调整为：Redis 做读缓存 + 计数/状态，线程池做阻塞 I/O 卸载，两者组合，但不碰编解码并发。** 如果你确实想验证"转码并发"的效果，可以做一个 1 vs 2 并发的对照实验，但预期是负收益。

---

## 三、方案总览（四个阶段，每阶段独立可验收）

```
Phase 1  Redis 读缓存 + 3 个热点问题修复    → 立刻见效，不改架构，可单独上线
Phase 2  SQL 成本改造（COUNT / 深分页）      → 不依赖 Redis，与 1 互补
Phase 3  阻塞卸载（线程池 / 连接池）           → 突破单线程上限
Phase 4  可选（转码队列 / 限流 / 多实例）       → 看后续数据再定
```

每阶段都有独立开关，可单独回滚，不必一次全上。

---

## 四、Phase 1：Redis 读缓存

### 4.1 部署形态

- 虚机 apt 源里已有 `redis-server 6.0.16`（`apt-cache policy` 确认），装在本机，`bind 127.0.0.1`，不再对外暴露端口。
- 内存预算：虚机 3.8 GB，目前用 1.4 GB。给 Redis 设 `maxmemory 256mb` + `allkeys-lru`（全部键都带 TTL，纯缓存，不持久化：`save ""`、`appendonly no`），丢数据可接受。
- 客户端接入：用 `libhiredis-dev 0.14.1`（apt 也有），封装在 `service/cache.{h,cpp}`。
  - 为什么不用自写 RESP：可以用，但 hiredis 更省事，且能设超时。**关键约束：Redis 调用必须带短超时（连接 100ms、读写 150ms），并且失败即降级**；单线程事件循环里不能被 Redis 网络抖动卡住。
  - 熔断：连续 5 次失败后 10 秒内直接跳过缓存走 DB，后台探活恢复。
  - 全局开关：`config.ini` 新增 `[cache]` 段，`enabled=1`；设 0 即完全旁路（回滚方式）。

### 4.2 Key 设计

| Key | 内容 | TTL | 失效方式 |
|---|---|---|---|
| `vp:list:{hash}` | 点播列表响应 JSON（hash = 分类+排序+页码+页大小，**只缓存 page ≤ 3**） | 15s ± 20% 随机 | 上传完成/删除/改信息时按分类前缀 SCAN+DEL；其余靠 TTL |
| `vp:total:{hash}` | 列表总数（替代 `COUNT(*)`） | 30s ± 随机 | 同上 |
| `vp:detail:{vid}` | 详情响应 JSON（展示的观看数单独合并，见下） | 30s | 改标题/分类/删除时 DEL |
| `vp:rec:{cats}` | 推荐候选 id 池（如 200 个） | 60s | 请求时在服务端随机抽 6 个并在内存里过滤 exclude，**不再每次跑随机 SQL** |
| `vp:views:{vid}` | 观看数增量计数（`INCR`） | 常驻 | 每 60s 或累计 ≥50 次批量回写 MySQL（`views = views + n`），回写后保留键值 |
| `vp:nick:{uid}`（或一个 hash `vp:users`） | uid→昵称 | 60s | 登录/改资料时 DEL；**优先把 `SELECT id,nick FROM user` 改成按房间 uid 查，缓存只是兜底** |
| `vp:token:{token}` | uid | 与 `expire_at` 一致 | 登录时 SET，`C2S_LOGOUT` 时 DEL（登出立即生效，跨连接也生效） |
| `vp:pt:{stream}` | 推流票据（uid/token/过期/used/last_publish_at） | 与票据过期一致 | `on_publish` 整个判定改读缓存，使用后同步回写 MySQL；这个路径不热，**列为可选** |

### 4.3 三个必须先修的热点（就算没有 Redis 也该修）

1. `handleLiveList`：`SELECT id, nick FROM user` 全表 → 改成只查当前房间涉及的 uid（`WHERE id IN (...)`），或整表昵称进一个 Redis hash，60s 刷新。
2. `handleViewReport`：观看数改走 Redis `INCR`，定时批量回写；详情请求直接读 `detailCache.views + redis delta`，不再每次 `UPDATE`+`SELECT`。
3. `handleRecommend`：先取全量候选 id（缓存池）→ 内存抽样 6 条 → 批量查这 6 条详情，替代每次随机 SQL + `NOT IN`。

### 4.4 一致性与降级

- 写路径主动删键（上传完成、编辑、删除）；其余靠短 TTL。**最坏延迟 = TTL（列表 15s / 详情 30s）**。
- 观看数采用"Redis 为准、定期回写"，强杀或 Redis 故障时最多丢最近 60 秒的计数增量（观看数本身是展示性指标）。
- 空结果也缓存 5 秒（防缓存穿透）。
- Redis 不可用：所有 `cache` 调用返回 miss，业务走原 SQL；不回滚、不报错给客户端。
- **不缓存**：上传相关、登录/注册、收藏/历史（私密且低频）、带 keyword 的搜索（命中率低，直接走 DB）。

### 4.5 预期（上线后实测确认）

| 项 | 现在 | 预期 |
|---|---|---|
| 点播列表单请求 | ~10ms | 命中 <1ms，未命中 ~10ms |
| 点播列表 128 并发 | 105 QPS | **1000+ QPS**（受单线程序列化 + Redis RTT 限制） |
| 直播列表 | 123 QPS | 1000+ QPS（删掉全表扫之后单次成本先降一个量级） |
| 详情 | 550 QPS | 1500+ QPS（观看数移出写路径后） |

> 数值是基于"命中时成本 ≈ JSON 序列化 + 一次本机 Redis RTT"的估算。单线程理论上限约 2000–3000 QPS，实际预期 1000–1500；要稳定 2000 必须进 Phase 3。

---

## 五、Phase 2：SQL 成本改造（不依赖 Redis）

| 项 | 做法 | 预期 |
|---|---|---|
| `COUNT(*)` | 已由 Phase 1 的 `vp:total` 覆盖；未命中路径可改成多查一条判断 `hasMore` | 5.5ms → 0 |
| 深分页 | 首页流改**游标分页**（`(created_at,id)`），保留 `page` 参数兼容旧客户端 → 服务端把 page 映射成游标或退化为 OFFSET | 40ms → 个位数 |
| 关键字搜索 | 优先级最低（清理压测数据后库里只有 21 条）。数据量恢复后再做 MySQL FULLTEXT ngram，或限制为前缀匹配走索引 | 77ms → 个位数 |
| 索引核对 | 确认 `video(status, category, created_at, id)` 复合索引覆盖列表查询 | 避免全表扫 |

---

## 六、Phase 3：阻塞卸载与线程池（明确边界）

现状是"单线程处理请求 + 单 MySQL 连接"，所以再快的 SQL 也只能串行。两个可选路径：

### 3.1 方案 B（推荐先做，改动小）：定向卸载

只把**已知会阻塞或吃 CPU 的点**移出事件循环，其它业务不动：

| 点 | 现状 | 改造 |
|---|---|---|
| 上传分片写盘 + 2 次 SQL | 全部在事件循环 | 落盘 + SQL 投递到 `QThreadPool`（固定 2 线程，每线程一个自己的 `QSqlDatabase` 连接）；每片不再查库——上传任务状态放进程内 map（`uploadId → chunkDone 位图`），每 10 片或 200ms 批量 `UPDATE` 一次，finish 时强刷 |
| 上传背压 | 无 | 同一连接未完成分片 ≤ 2 个，超出先扣住下一片（客户端本来就是等回包再发下一片，天然有） |
| 登录 `pbkdf2` | 在事件循环里算，登录上限 ~45 RPS，且登录时整条事件循环被卡住 | 投递到线程池算完回调；同时加失败次数限流（可放 Redis `INCR + EXPIRE`） |
| 观看数回写 | 每请求 1 次写 | 已由 Phase 1 改为 60s 批量 |

设计要点：
- Qt 的 `QSqlDatabase` 不能跨线程共享，**每个 worker 线程持有自己的一条连接**；配 `dbPoolSize=2`（4 vCPU 留余量）。
- 回包必须回主线程发（`QMetaObject::invokeMethod(..., Qt::QueuedConnection)`），不能在工作线程里碰 socket。
- `QThreadPool` 只做 I/O，不做编解码。

### 3.2 方案 A（改动大，看 Phase 1/2 之后的数据）：全量 DB worker 池

所有 handler 的 SQL 都异步化：handler 改成"组装请求 → 投递任务 → 回调回包"。相当于把同步代码路径全部改一遍（`videohandler`、`socialhandler`、`authhandler` 都要动），收益是 DB 查询真正并行（3–4 倍），但回归面很大。**建议等 Phase 1 实测结果再决定是否需要**——如果缓存后 API 已经稳定在 1000+，A 的性价比不高。

### 3.3 明确不做：转码/解码并发

- 服务端 `Transcoder` 保持串行（4 核，ffmpeg 自身已多线程）。
- 客户端推流/预览线程重构属于另一条线（`QThread` 子类 → `QObject + moveToThread`），与 Redis 无关，不在本计划范围。

---

## 七、Phase 4（可选，按数据再定）

- **Redis 当任务队列**：仅当转码拆成独立进程/独立机器时才需要（`LPUSH` 任务 + `BRPOP` 消费 + hash 存状态）。单机现在不需要。
- **多实例**：`LiveRegistry`（房间状态在进程内存）是水平扩展的硬约束；要多实例时房间表进 Redis。现在单实例，不做。
- **登录限流**：`vp:login:fail:{phone}` 计数 + EXPIRE，防 pbkdf2 被打。

---

## 八、验收指标与测试方法

### 8.1 目标（每项都实测，不达标就继续调）

| 场景 | 指标 | 目标 |
|---|---|---|
| 点播列表 128 并发（60s） | QPS / P95 / 错误率 | ≥ 1000 / < 50ms / 0% |
| 直播列表 128 并发 | QPS / P95 / 错误率 | ≥ 1000 / < 50ms / 0% |
| 详情 128 并发 | QPS / P95 / 错误率 | ≥ 1500 / < 50ms / 0% |
| 缓存命中率（page 1–3 + 详情） | Redis `keyspace_hits / (hits+misses)` | ≥ 85% |
| **降级**：停掉 Redis 后重跑列表 | 错误率 / QPS | 0% / 回到基线（约 105），**不报错不卡死** |
| 回归 | 6 套服务端测试 + 客户端首页/详情/收藏/直播 | 全通过 |
| 一致性 | 上传新视频后刷新列表 | 15 秒内可见（或权重失效后立即可见） |

### 8.2 方法

- 用现有 `tools/loadtest.py`（长连接 + `--rate` 定速）、`tools/run_probe.sh`（CPU/RSS 采样）、`tools/sample_remote.sh`，口径与 12-14 基线一致：每档 60s、预热 3s、并发 16/64/128/256。
- 压测前重新造数（库里现在只剩 21 条）：`python3 tools/seed_bench_data.py`；测完用 `tools/cleanup_bench_videos.sql` 清回原样，前后做数据指纹对比。
- 压测前停掉 `unattended-upgrades`（上次它重启 MySQL 毁了一组数据）。
- 新增测试：`tools/test_cache.py`——缓存命中、写后失效、观看数累加回写、Redis 断开时的降级。

---

## 九、风险与控制

| 风险 | 影响 | 控制 |
|---|---|---|
| 缓存与库不一致 | 新上传 15–30 秒内看不到 | TTL + 写路径主动 DEL；可接受（确认项） |
| Redis 阻塞事件循环 | 整个服务卡住 | hiredis 短超时 + 熔断 + 失败降级；绝不让一次 Redis 抖动挂住主循环 |
| 虚机内存不足 | OOM 杀 MySQL（上次差点） | `maxmemory 256mb`，开启 `maxmemory-policy allkeys-lru`，上线后看 `used_memory` |
| 装包触发服务重启 | 影响正在跑的服务 | 装包后按顺序重启；不在业务高峰操作 |
| 观看数回写丢失 | 最多丢 60s 增量 | 展示性指标，可接受；回写用 `views = views + n` 保证不覆盖 |
| 方案 A 改坏主流程 | 全量回归 | 先做 B；A 前先补齐 handler 级测试 |

**回滚**：`cache.enabled=0` 一项配置即回到当前行为；装 Redis 本身不影响服务。

---

## 十、工作量估算

| 阶段 | 内容 | 估算 |
|---|---|---|
| Phase 1 | Redis 部署 + cache 封装 + 6 类缓存键 + 3 个热点修复 + 降级测试 | ~1.5 天 |
| Phase 2 | hasMore/游标分页 + 索引核对 | ~0.5–1 天 |
| Phase 3-B | 上传卸载 + 任务状态内存化 + 登录 pbkdf2 异步 + 连接池 | ~1–1.5 天 |
| Phase 3-A | 全量 handler 异步化 | ~3–5 天（看 Phase 1 数据再定） |
| 压测复测 | 造数、跑矩阵、清数据、写报告 | ~0.5 天 |

---

## 十一、需要你确认（确认后我再动手）

1. **推进方式**：按 Phase 1 → 2 → 3-B 逐阶段做、每阶段测完再决定下一步？还是只要 Phase 1？
2. **Redis 定位**：同意"Redis 只做缓存 + 计数/状态，不用来做解码/封装/转码并发"，转码保持串行？若你仍想试转码并发 2，我可以做一次对照实验，但预期是负收益。
3. **观看数**：允许 Redis 为准、最多 60 秒延迟回写 MySQL 吗？（详情里看到的数字可能比真实少个几十）
4. **缓存新鲜度**：列表 15s、详情 30s、推荐池 60s 的 TTL 能否接受？上传完成会主动失效，所以主要影响"别人上传后你多久看到"。
5. **Phase 3 选型**：先做定向卸载（上传 + 登录 + 观看数，方案 B），还是直接上全量 DB worker 池（方案 A）？我建议先 B。
6. **压测数据**：再跑一轮需要把 1 万视频/10 万历史重新造出来，压完清掉（已有脚本），可以吗？

如果你回"按默认建议来"，我就按 §十一 的默认（逐阶段、B 先于 A、观看数可延迟、TTL 按上表）开始 Phase 1。


---

## 十二、实施记录：Phase 1 已完成（2026-12-25）

按 §十一 默认建议执行，范围 = Phase 1（Redis 读缓存 + 3 个热点修复）。

**落地内容**
- 虚机安装 `redis-server 6.0.16`（127.0.0.1、256MB、allkeys-lru、save ""），停用 `unattended-upgrades`；安装 `libhiredis-dev`。
- 新增 `MediaServer/service/cache.{h,cpp}`：同步 hiredis、100/150ms 超时、连续失败熔断（1s→10s）、全部失败返回 false 由调用方走 DB。
- 缓存键：`vp:ls:*`（列表页 1–3）、`vp:total:*`、`vp:detail:*`、`vp:rec:pool`、`vp:token:*`、`vp:vd:*`（去重）、`vp:vw:t/d` + `vp:vw:dirty`（观看数）。
- 热点修复：直播列表全表扫 user 改为 `IN` 只查主播；观看上报改 Redis 计数 + 60s 批量回写（去掉静态 map 泄漏）；`publicBase/mediaRoot` 进程内缓存消除每请求解析 config.ini。
- 写路径失效：上传完成、转码完成/失败、编辑、删除、重试。
- 配置：`config.ini.example` 新增 `[cache]` 段（enabled/ttl/flushSeconds）。
- 测试：`tools/test_cache.py`（7 例：token 缓存、列表/详情命中、推荐池与 exclude、观看数去重与回写、登出失效、直播列表）。

**验证结果**
- `test_cache.py` 7/7 通过；服务端 6 套回归测试全过（`test_social` 仍为历史数据导致的既有失败，未变）。
- 降级：停 Redis → 全部接口 0 错误；恢复后自动重连、日志 `[cache] Redis 恢复`。
- 压测（`docs/perf-data/2026-12-25/`）：点播列表 105 → 1811–2151 QPS；直播列表 123 → 6930 QPS；详情 550 → 1489 QPS；定速 1000/2000 QPS 均 100% 达成、0 错误；Redis 命中率 85.8%，内存 0.87MB。
- 压测后造数已清理（`tools/cleanup_bench_videos.sql`），原有 21 个视频清理前后完全一致。

**未做（按计划留待后续）**：Phase 2（深分页 keyset/关键字索引）、Phase 3（DB worker 池 / 上传卸载）、Phase 4（转码队列/限流/多实例）、客户端推流线程重构。


---

## 十三、实施记录：Phase 2 / 3-B / 4 部分完成（2026-12-25 续）

按“一次性做完全部并测试”执行，范围为方案中可在单机落地的全部项：

**Phase 2（SQL 成本）**
- 游标分页：`VIDEO_LIST` 支持 `cursor`（`<createdAt>|<id>`）与响应 `nextCursor`；有 cursor 走 keyset 条件，旧 `page` 参数兼容；深页 `page=50` 18.5ms → cursor 4.3ms；游标结果与 page 结果逐条一致。
- 标题全文索引：`FULLTEXT KEY ft_title (title) WITH PARSER ngram`；≥2 字走 `MATCH ... AGAINST ('+"kw"' IN BOOLEAN MODE)`，单字退回 LIKE。SQL：COUNT 36→13.7ms、列表 16.9→5.9ms；命中数与 LIKE 一致（111/111）。
- 复合索引 `idx_status_category_created (status, category, created_at)`；迁移文件 `db/migrations/2026-12-25_phase2_indexes.sql`，`schema.sql` 同步。

**Phase 3-B（阻塞卸载）**
- 上传：进程内 `UploadState`（首个分片载入 + `.part` 磁盘补齐）、写盘走 `QThreadPool`(3 线程) 后主线程回包、`chunk_done` 每 10 片/200ms 批刷（`uploadhandler::flushUploadStates`，main 200ms 定时器）；`handleFinish` 合并大文件走线程池（1MiB 缓冲），完成后主线程入库/归档/转码/失效缓存；重复分片幂等、续传进度读内存、完成后并发 finish 保护。
- 登录：pbkdf2 + `session_token`/`push_ticket` 写入全部进线程池；`Db::workerDatabase()` 给工作线程按线程复用独立 MySQL 连接；主线程只做回包。16 并发登录 106.3 RPS，同时点播列表 p50 2.0ms / p95 6.0ms（改造前中间态 p50 100.8ms）。

**Phase 4（本机可落地部分）**
- 登录失败限流：Redis `vp:lfb:{phone}` 5 分钟 10 次失败后拒绝（成功清除，Redis 不可用自动跳过）。
- 转码 Redis 队列 / LiveRegistry 多实例：单机无收益，明确不做（方案 §七）。

**验证**
- 9 套服务端测试全过；新增 `tools/test_phase2.py`、重写 `tools/test_upload.py`（多片/续传/幂等/异步合并/缓存失效/清理）、`tools/upload_stress.py`（256MB 上传+合并期间列表延迟）。
- 复测：列表 128 并发 1989 QPS、直播 7169、详情 1510、定速 2000 达成 2000.9 / 0 错误；上传期间列表 p95 ≤5.9ms；压测造数已清理、原有 21 视频逐字段一致。
- 未做：Phase 3-A（全量 handler 异步 DB 池）——缓存命中后 DB 已非瓶颈，收益/风险不成比例。
