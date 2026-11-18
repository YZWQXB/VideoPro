# 后台测试素材入库与功能测试报告

- 日期：2026-11-17
- 环境：MediaServer @ 192.168.81.130:9000（Qt 5.15.3 / MySQL 8 / nginx）
- 客户端：VideoPro（Qt 5.12.11 MinGW）

## 1. 素材来源与合规性

全部来自公开可免费下载的测试素材站 `test-videos.co.uk`：

- **Big Buck Bunny** / **Sintel**：Blender 基金会开源电影，CC-BY 授权
- **Jellyfish**：公开测试片源（水母实拍）

下载后按分类入库，共 7 个有效文件（另 1 个下载残缺文件用于验证失败路径）。

## 2. 入库结果（vid 38–45）

| vid | 标题 | 分类 | 源文件 | 状态 |
| --- | --- | --- | --- | --- |
| 38 | Big Buck Bunny 短片 10s（CC-BY Blender） | 动画 animation | 991 KB | ✅ 可播 |
| 39 | Big Buck Bunny 高清片段（2MB） | 动画 animation | 2.0 MB | ✅ 可播 |
| 40 | Big Buck Bunny 高码率长片段（5MB） | 娱乐 entertainment | 5.0 MB | ✅ 可播 |
| 41 | Sintel 预告片 10s（CC-BY Blender） | 动画 animation | 1.0 MB | ✅ 可播 |
| 42 | Sintel 特效合成片段（VFX 演示） | 科技 tech | 270 KB（残缺） | ❌ 转码失败 status=2 |
| 43 | 水母生态实拍 10s | 知识 knowledge | 1.0 MB | ✅ 可播 |
| 44 | 水母生态特写（2MB） | 知识 knowledge | 2.0 MB | ✅ 可播 |
| 45 | Sintel 特效合成片段（VFX 演示） | 科技 tech | 1.0 MB | ✅ 可播 |

落盘结构（按分类目录）：

```
/var/media/categories/<category>/<vid>.<ext>     # 源文件
/var/media/hls/<category>/<vid>/index.m3u8       # 切片
/var/media/cover/<vid>.jpg                       # 缩略图
```

## 3. 测试结果（补齐接口后复测）

`tools/test_admin.py`：**26 通过 / 0 未通过**

| 分组 | 用例 | 结果 |
| --- | --- | --- |
| 列表 | 分页列表、字段完整、只返回可播条目 | PASS |
| 分类筛选 | 六大分类逐一命中、非法分类返回空 | PASS |
| 搜索 | 中英文关键词命中、无结果返回 0 | PASS |
| 详情/预览 | 按 vid 查详情、HLS 拉取 200、封面 200 | PASS |
| 推荐 | 6 条、刷新换批无重叠 | PASS |
| **编辑** | 改标题/描述 → 详情同步变化 | PASS |
| **编辑** | 改分类 → 磁盘目录跟随、HLS 仍可播 | PASS |
| **删除** | 删库 + 清切片/源文件/封面，之后查不到 | PASS |
| **下载** | `downloadUrl` 返回原始文件（1.0 MB，200） | PASS |

持久化：`systemctl restart mediaserver` 后 total 与分类分布不变 → PASS

## 4. 本次补齐的能力

| 能力 | 实现 |
| --- | --- |
| 描述字段 | `video.description VARCHAR(512)`，列表/详情/编辑都带上 |
| 编辑 | `C2S_VIDEO_UPDATE(0x0043)`：标题/分类/描述/上下架；改分类会同步搬移 HLS 目录与源文件 |
| 删除 | `C2S_VIDEO_DELETE(0x0044)`：先删库（收藏/历史靠外键级联），再清切片目录、源文件、封面 |
| 下载 | nginx `location /media/` → `/var/media/categories/`，接口返回 `downloadUrl` |
| 客户端入口 | 首页卡片右键：收藏 / 编辑信息 / 下载源文件 / 删除视频 |

权限：编辑与删除都校验归属，操作别人的视频一律返回"视频不存在"（不泄露存在性）。

## 4.1 仍存在的问题

1. ~~转码后自动抽封面不稳定~~ **已澄清：是部署假象，不是代码缺陷**。样本 38-45 上传于 18:04，而含封面代码的二进制直到 18:15 才真正编译成功（跨平台同步时 tar 保留了 Windows 旧 mtime，make 判定无需重编）。修复部署流程后，批量上传 5 个（含真实素材）全部自动生成封面，`tools/test_cover_pipeline.py` 已把该行为固化为回归测试。
2. **音乐/游戏分类缺真实素材**：公开测试源里没有这两类内容，目前仍是早前的测试文件，需你提供素材或指定来源。
3. ~~失败任务无界面~~ **已修复**：列表新增 `status` 过滤（默认 1），详情返回 `status` 字段；上传管理页新增「转码失败任务」面板（重试 / 删除 / 刷新），协议新增 `C2S_VIDEO_RETRY(0x0045)`。见第 6 节。

## 5. 复现命令

```bash
# 批量入库
python tools/seed_samples.py 192.168.81.130 9000 <文件> "<标题>" <分类>

# 综合测试
python tools/test_admin.py 192.168.81.130 9000

# 补封面（源文件缺失时用 HLS 抽帧）
sudo bash /tmp/backfill.sh
sudo bash /tmp/fixcover.sh <vid> [vid...]
```

## 6. 转码失败任务可见性（本轮修复）

| 改动 | 说明 |
| --- | --- |
| 列表 `status` 参数 | 默认 1（行为不变）；传 2 可查失败任务，传 0 可查待转码 |
| 详情返回 `status` | 管理端能区分 0 待转码 / 1 可播 / 2 失败 |
| `C2S_VIDEO_RETRY(0x0045)` | 源文件还在则重置为待转码并重新入队；文件丢失回 1006 |
| 客户端面板 | 上传管理页「转码失败任务 (N)」→ 列表 + 重试转码 / 删除 / 刷新 |

验收：`tools/test_failure_visibility.py` 4/4 通过（上传损坏文件 → 详情 status=2 → 列表可按 status=2 查到 → 重试可用 → 删除清理）。

回归：auth 11 / video 14 / recommend 11 / admin 26 / failure 4，共 **66 项全绿**。

## 7. 修复：点电视播放后客户端崩溃/退不出

**现象**：电视频道页点任意频道，客户端播放几秒后卡死或直接退出。

**定位过程**：
1. `--play <m3u8>` 单开播放器正常 → 排除播放器本身；
2. 加调试钩子走真实点击链路（`--tv-play`）→ 复现，日志里 `Opening '.../1080p.m3u8' for reading` 每秒刷上百次；
3. 抓线程栈/gdb 观察 → 读线程在**死循环重开播放列表**。

**根因（两处叠加）**：

- 这些频道是 **24 秒循环流**（3 个分片播完即 EOF），`VideoPlayer` 读线程在 `av_read_frame < 0` 时只 `SDL_Delay(10)` 就 `continue`，300 次后置 `readFinished` 却**不跳出循环**，于是每 10ms 重开一次播放列表，CPU 与网络被打满，界面失去响应。
- 中断回调只在"首次连接 5 秒内"返回 1，**播放阶段不响应退出标志**；`stop(true)` 里 `while(!readThreadFinished)` 死等 → 关窗/退出时进程卡住。

**修复**：

| 文件 | 改动 |
| --- | --- |
| `videoplayer.cpp` | 取包失败改为退避重试（300ms × 5）后 `readFinished=true` 并 `break`，不再无限重开播放列表 |
| `videoplayer.cpp` | `Runner` 增加 `quit` 指针，中断回调优先检查退出标志，`stop(true)` 能立刻打断阻塞中的网络读 |

**验证**：`--tv-play` 连续点击日志中播放列表重开从数百次降到 3 次，进程 4.5 秒后正常退出（code 0），画面正常播放。

**遗留（非阻塞）**：直播流没有真实总时长，控制栏仍显示 `88:80:54` 这类无意义数字，后续可对 live 隐藏总时长/进度条。
