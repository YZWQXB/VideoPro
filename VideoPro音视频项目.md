# VideoPro 音视频项目

## 核心知识点

### TCP 粘包与半包

通用解法有四类：定长包、分隔符、长度前缀（TLV）、以及 HTTP 的 `Content-Length`（本质也是长度前缀）。VideoPro 用的是**长度前缀 + 增量缓冲**：先读固定 6 字节头，从里面拿到长度，凑够一整帧再吐给业务层 `FrameDecoder::feed()`。

```cpp
m_buf.append(bytes);                 // 1. 新字节先进缓冲
int offset = 0;
while (m_buf.size() - offset >= 6) { // 2. 至少够读一个头
    len = readU32BE(p);              // 3. 读长度
    if (len < 2 || len > kMaxFrameBytes) {  // 4. 先卡上限再算总长！
        m_error = "非法帧长度"; m_buf.clear(); return {};
    }
    total = 4 + len;
    if (m_buf.size() - offset < total) break;   // 5. 半包：等下次
    f.cmd = readU16BE(p + 4);
    f.body = m_buf.mid(offset + 6, len - 2);
    out.append(f);
    offset += total;                 // 6. 粘包：继续解下一帧
}
m_buf.remove(0, offset);             // 7. 只删已消费的，半包尾巴留下
return out;                          // 一次可返回多帧
```

两个动作分别治两种病：`break` + 保留尾部治半包；`while` + `offset` 递增治粘包。注意先校验长度上限再判断字节是否够，否则声明一个超大 `len` 就能让服务端一直缓存撑爆内存。

### 二进制协议设计

**为什么不用 JSON-over-HTTP？**

- 分片上传是硬约束：单帧 body 上限 2 MiB，1 MiB 二进制放进 JSON 要 base64 膨胀 33%；自研帧让二进制直接当 body，头里只放元数据。
- Qt 5 没有内置 HTTP Server（`QHttpServer` 到 Qt 6.4 才有），`QTcpServer` + `FrameDecoder` 比塞第三方 Web 框架轻。
- 22 条命令固定编号，`dispatch()` 直接查表；响应码 = 请求码 `| 0x8000`，不用维护两张映射表。
- 教学目的：HTTP 的 `Content-Length` 把 TCP 粘包/半包藏起来了，自研协议把最本质的网络编程问题暴露出来。

注意加密是传输层的独立选择：换成 HTTP 并不会自动变安全。项目目前 TCP 9000 业务链路仍是明文，推流则走了 RTMPS。

### FFmpeg 解封装/解码

**解封装（demux）处理的是"容器"，解码（decode）处理的是"编码"**

MP4/HLS 是容器，里面的 H.264/AAC 才是编码格式。解封装只负责从容器里把压缩数据按流取出来，解码才把压缩数据还原成能显示的像素和能播放的采样。

| 结构体 | 属于哪层 | 装的是什么 |
| :--- | :--- | :--- |
| `AVFormatContext` | 解封装 | 容器上下文、流数组、`duration`、文件名、中断回调 |
| `AVStream` | 解封装 | 单条流的 `index`、`codec_type`、`time_base` |
| `AVCodecContext` | 解码 | 解码器状态：`width/height/pix_fmt/sample_rate/channels` |
| `AVPacket` | 解封装输出 | **压缩**数据 + `stream_index/pts/dts`，可能对应 0/1/N 帧 |
| `AVFrame` | 解码输出 | **原始**数据 `data[]/linesize[]` + `pts` |
| `SwsContext` / `SwrContext` | 后处理 | YUV→RGB32、任意采样格式→S16 |

![image-20261203192854034](C:\Users\Lenovo\AppData\Roaming\Typora\typora-user-images\image-20261203192854034.png)

#### 1. 读线程：只解封装，不解码（`videoplayer.cpp:460-615`）

- `av_read_frame()` 每次吐出一个 `AVPacket`，带 `stream_index`；按索引入 `videoq` / `audioq`，其他流直接 `av_free_packet()`。
- `packet_queue_put()` 内部调 `av_dup_packet()` 做深拷贝，所以读线程可以复用同一个 `AVPacket` 对象。
- 队列水位限制：音频 512 KB、视频 4 MB。满了就 `SDL_Delay(10)` 暂停读取——但 `seek_req` 时必须放行，否则缓冲一满跳转永远进不来。
- `av_read_frame()` 返回 `< 0` 不立刻判结束：被 seek 打断就直接重试；连续失败要攒到 `DelayCount >= 40`（约 2 秒）才置 `readFinished`，而且**线程不退出**，继续 50ms 轮询等 seek/quit。HLS 分片边界会频繁产生这种"假 EOF"。

#### 2. 视频解码线程（`videoplayer.cpp:93-208`）

```text
非阻塞取包 → FLUSH 包? → 等 audio_clock → avcodec_decode_video2
           → PTS 换算/同步 → seek 丢帧 → sws_scale → QImage → 信号
```

- `got_picture` 可能为 0（B 帧重排、解码器缓存未吐帧），这是正常的，仍要释放 packet。
- 时间戳：`video_pts = best_effort_timestamp × 1e6 × av_q2d(video_st->time_base)`；`av_q2d()` 把有理数 time_base 转成"每 tick 多少秒"。
- `synchronize_video()` 用 `video_clock += frame_delay + repeat_pict×frame_delay/2` 补偿重复帧。
- 同步策略：**音频当主时钟**，视频线程在 `video_pts > audio_pts` 时 `SDL_Delay(5)` 追音频。
- `sws_getContext(..., AV_PIX_FMT_RGB32, SWS_BICUBIC)` → `sws_scale()` → `QImage(out_buffer_rgb)` → `.copy()` 深拷贝 → `emit SIG_getOneImage()`，靠 Qt 队列连接跨线程送到 UI 线程。

#### 3. 音频回调（`videoplayer.cpp:738-904`）

SDL 设备线程按 `len` 主动要数据，不自己开线程：

1. `audio_buf_index >= audio_buf_size` 时调 `audio_decode_frame()` 填内部缓冲；
2. 里面 `packet_queue_get()` → `avcodec_decode_audio4()`；**一个音频 packet 可能含多帧**，靠 `audio_pkt_size -= ret` 循环吃完；
3. 时间戳 `audio_clock = pkt.pts × av_q2d(audio_st->time_base) × 1e6`，无 pts 时退回 `audioFrame->opaque`；
4. `swr_alloc_set_opts()` + `swr_init()` + `swr_convert()` 转成 S16，`SDL_MixAudioFormat()` 带音量填进 `stream`。

`getCurrentTime()` 直接返回 `audio_clock`——进度条显示的就是音频时钟。解码就在回调里发生，回调是播放的驱动心跳，不是可选的辅助函数。

#### 4. seek 为什么这么绕

`seek()` 只置 `seek_pos/seek_req`；中断回调立刻打断阻塞中的 `av_read_frame()`；`av_rescale_q()` 把微秒换成流的 time_base，`AVSEEK_FLAG_BACKWARD` 落到目标前的关键帧；然后清两个队列、往队列塞 `FLUSH` 包触发 `avcodec_flush_buffers()`，并把 `audio_clock` 和 `video_clock` **一起**对齐到 `seek_pos`。少清一个时钟，后跳时视频就要干等音频追上来。最后再用 `seek_flag_video` 丢掉关键帧到目标时间之间的帧。

#### 5. 收尾顺序

`quit=1` → 中断回调打断阻塞 IO → 清队列 → 等视频线程结束 → `avcodec_close()` → `avformat_close_input()` → `readThreadFinished=true`。`stop(true)` 用 `while (!readThreadFinished) SDL_Delay(10)` 忙等，属于已知技术债。

### 音视频同步

音视频同步的本质是：**两条独立的解码链路，必须对齐到同一个时间轴**。可选方案有三种——以音频为主时钟、以视频为主时钟、以外部系统时钟为主时钟。VideoPro 选的是最经典的**音频主时钟**：声卡按采样率匀速消费，节奏最稳；视频帧则通过"等"来追音频。

注意这里说的是两个**时钟变量**（`double` 类型的微秒数值），不是定时器；唯一的周期驱动是 SDL 设备线程，Dialog 的 500ms 定时器只刷新进度条，不参与同步。

![image-20261203195155554](C:\Users\Lenovo\AppData\Roaming\Typora\typora-user-images\image-20261203195155554.png)

#### 1. 先把单位统一

所有时钟都是 `double` 类型的**微秒**。FFmpeg 的 `time_base` 是有理数（ticks/秒），`av_q2d()` 把它转成"每 tick 多少秒"：

```cpp
秒   = ticks * av_q2d(stream->time_base);
微秒 = ticks * av_q2d(stream->time_base) * 1000000;
```

seek 时反过来用 `av_rescale_q(seek_pos, {1, AV_TIME_BASE}, stream->time_base)` 把微秒换回流的 tick。

#### 2. 音频主时钟：解码时赋值（`videoplayer.cpp:851-859`）

```cpp
if (pkt.pts != AV_NOPTS_VALUE)
    is->audio_clock = pkt.pts * av_q2d(is->audio_st->time_base) * 1e6;
else
    is->audio_clock = (*(uint64_t *)audioFrame->opaque)
                      * av_q2d(is->audio_st->time_base) * 1e6;
```

要点：它在 `audio_decode_frame()` 里更新，**不是**在 `audio_callback()` 每次混音时更新。所以 `audio_clock` 表示"最近解出的音频帧时间戳"，会略微领先实际听到的位置（内部缓冲里还有若干帧待 `SDL_MixAudioFormat()` 消费）。`getCurrentTime()` 直接返回它，进度条、观看进度上报都以此为准。

#### 3. 视频从时钟：用帧间隔推算（`videoplayer.cpp:216-237`）

```cpp
if (pts != 0) is->video_clock = pts; else pts = is->video_clock;
frame_delay = av_q2d(is->video_st->codec->time_base);
frame_delay += src_frame->repeat_pict * (frame_delay * 0.5);
is->video_clock += frame_delay;
```

`repeat_pict` 补偿隔行扫描的重复场；`video_clock` 存的是**下一帧的预期显示时间**。当前帧的显示 PTS 用 `pFrame->best_effort_timestamp`（B 帧重排时 `pFrame->pts` 可能无效），乘以 `1e6 * av_q2d(video_st->time_base)` 得到微秒。

#### 4. 每帧的同步决策（`videoplayer.cpp:143-151`）

```cpp
while (1) {
    if (is->quit) break;
    if (is->audioq == NULL || is->audioq->size == 0) break;
    audio_pts = is->audio_clock;
    video_pts = is->video_clock;
    if (video_pts <= audio_pts) break;
    SDL_Delay(5);
}
```

视频超前就 5ms 一轮地等；音频队列为空（纯视频或音频尚未到达）直接跳过等待。注意**只等不丢帧**：视频落后于音频时会立刻显示，不做丢弃或追帧，长时间解码不过来会持续落后。同步精度就是 5ms 轮询粒度。等待循环在解码**之前**，比较的是上一帧推算出的 `video_clock`。

#### 5. seek 时的同步复位（`videoplayer.cpp:501-555`）

1. `seek()` 只置 `seek_pos/seek_req`，`interrupt_callback` 立刻打断阻塞中的 `av_read_frame()`；
2. `av_seek_frame(..., AVSEEK_FLAG_BACKWARD)` 落到目标前的关键帧；
3. 清空两个 `PacketQueue`，各塞一个 `FLUSH` 假包；
4. **两个时钟一起对齐**：`audio_clock = seek_pos`、`video_clock = 0`、`seek_time = seek_pos`、`seek_flag_audio/video = 1`；
5. 视频线程遇到 `FLUSH` 调 `avcodec_flush_buffers()` 并再次清零 `video_clock`，解码后丢弃 `video_pts < seek_time` 的帧；音频线程遇到 `FLUSH` 清解码器，若 `audio_clock < seek_time` 也跳过。

只清 `video_clock` 而不动 `audio_clock`，后跳时视频帧会卡在"等音频追上来"的循环里几秒——这是分析文档第八节 #1 的三个根因之一。另外队列满的节流分支必须让 `seek_req` 放行，否则跳转标志永远进不来。

#### 6. 暂停与进度条的耦合

- 暂停时 `video_thread` 每 10ms 轮询、`audio_callback` 直接把 `stream` 清零返回静音，两个时钟都不推进，恢复后自然对齐。
- `Dialog::slot_TimerTimeOut()` 每 500ms 读 `audio_clock` 回写进度条；`setValue()` 自己也会发 `valueChanged`，曾导致每 500ms 误触发一次 seek。现在用 `m_syncingProgress` 标志区分"程序回写"和"用户拖动"（`dialog.cpp:300-335`）。
- 续播要等 `SIG_TotalTime` 拿到 `duration` 后才有意义，`m_pendingSeek` 在 `slot_getTotalTime()` 里落地，并限幅到 `总时长-2` 秒（`dialog.cpp:288-296`）。

### 生产者消费者

> 待补充：`PacketQueue` 的生产者（读线程）与消费者（视频线程 / SDL 音频回调）模型。

### HLS 原理

**HLS = 关键帧对齐的短切片 + 文本清单索引 + 普通 HTTP 分发 + 客户端滚动拉取**，用文件系统的简单性换掉了实时协议的复杂性。

HLS 的本质一句话就能概括：**把一条视频流切成一堆几秒钟的小文件，再写一个文本清单把它们按顺序串起来，用普通 HTTP 服务器发出去**。客户端不需要专用协议，只要会下载文件、会解码就行。

HLS 的所有机制都围绕这两个产物展开：

- **`.m3u8`**：UTF-8 文本，纯索引，不含任何媒体数据。它告诉客户端"有哪些分片、多长、按什么顺序播"。
- **`.ts`**：MPEG-TS 容器，装真正的音视频压缩数据。项目里点播是 `seg_%03d.ts`，直播是 nginx-rtmp 生成的分片。

播放器拿到 m3u8 后，按 URI 一片一片 HTTP GET，拼成一条连续的流喂给解码器。这就解释了项目架构里为什么视频分发可以完全交给 nginx 静态文件——服务器不需要懂媒体，只需要会发文件。

#### 两级播放列表与自适应码率

服务端通常不只生成一份 m3u8，而是生成"主清单 + 若干子清单"：

![image-20261203201628124](C:\Users\Lenovo\AppData\Roaming\Typora\typora-user-images\image-20261203201628124.png)

HLS 的关键设计取舍都藏在细节里。先说 m3u8 里几条决定性标签：

- `#EXTM3U`：文件头，必须是第一行。
- `#EXT-X-TARGETDURATION`：所有分片时长的上限取整值。客户端据此决定缓冲多少片才敢播，直播里通常是 3~6。
- `#EXT-X-MEDIA-SEQUENCE`：列表中第一个分片的序号。直播每滑出一片，这个值就 +1；客户端靠它判断"列表更新了"。
- `#EXTINF:<秒数>,`：紧跟的分片时长。seek 时客户端把它累加成时间轴，所以 seek 精度天然就是"一片"。
- `#EXT-X-ENDLIST`：**有无这行是点播和直播的分界线**。有它 = 列表固定，播完就停；没有 = 直播，客户端必须周期性重拉列表。

#### 点播 vs 直播：滑动窗口

直播的 m3u8 不是完整清单，而是一个**不断滚动的时间窗口**：nginx-rtmp 每切出一片（项目里 `hls_fragment 3`），就把新片追加进列表、把超过 `hls_playlist_length 30` 的旧片删掉。客户端每隔一个分片时长重新 GET 一次 m3u8，发现序号变了就下载新片。

![image-20261203201819284](C:\Users\Lenovo\AppData\Roaming\Typora\typora-user-images\image-20261203201819284.png)

#### 四个绕不开的底层机制

**1. 分片必须从关键帧开始。** TS 分片能独立解码的前提是"每片第一帧是 IDR 关键帧"，否则丢掉前面的参考帧就解不出画面。这就是 `transcoder.cpp:108-129` 两套参数的由来：

| 模式 | 命令 | 切片粒度 | 代价 |
| :--- | :--- | :--- | :--- |
| 默认 | `-c copy` | 只能切在源视频关键帧，实测 5–8 秒 | 零 CPU，但 seek 只能落到这些点上 |
| precise | `-c:v libx264 -g 48 -force_key_frames expr:gte(t,n_forced*2)` | 强制每 2 秒一个关键帧 | 重编码，慢，但 seek 精确到 2 秒 |

`-hls_time 6`（默认，来自 `media/hlsTime`）只是"期望片长"，FFmpeg 实际只会在**下一个关键帧**切片，所以时长必然不均；precise 模式则改用 2 秒。`-hls_list_size 0` 表示点播保留全部分片（不滚动），列表末尾带 `#EXT-X-ENDLIST`。

**2. 为什么用 TS 而不是 MP4 分片。** MPEG-TS 是"自同步"容器：188 字节定长包、同步字节 `0x47`、每片自带 PAT/PMT。客户端下载任意一片都能独立解封装，不依赖前一片的索引。MP4 的 `moov` box 在文件头，直接拼接会有索引冲突——新版 HLS 的 fMP4 方案解决了这个问题，但本项目用的是经典 TS。

**3. 客户端侧 FFmpeg 做了什么。** `avformat_open_input()` 传入 m3u8 路径时，FFmpeg 的 `hls` demuxer 自动接管：拉 master → 选子列表 → 逐片 HTTP GET → 把多个 TS **虚拟成一个连续流**，上层的 `av_read_frame()` 完全感知不到分片边界。所以前面讲的读线程、PacketQueue、音视频同步那套代码一行都不用改。代价是网络异常会漏到解封装层，这就是 `videoplayer.cpp:565-580` 那段"假 EOF"处理的来源：HLS 在分片衔接、seek 后、网络抖动时会连续返回 `< 0`，代码用 `DelayCount >= 40`（约 2 秒退避）才判结束，而不是看到一次错误就当播完。

**4. 直播和点播在项目里是两条独立链路。** 点播由 `Transcoder` 起 ffmpeg CLI 预切好，存 `/var/media/hls/<分类>/<vid>/`，客户端拿 `hls_url` 直接播；直播由 nginx-rtmp 边收 RTMP 推流边切，存 `/var/media/livehls/`，走 `/live-hls/` 独立 location 并强制 `Cache-Control: no-cache`（`nginx.conf:64-67`），避免 CDN 缓存住滚动列表。两者目录刻意分开，防止清理逻辑误删。

### 分片上传与断点重传

![image-20261204213718367](C:\Users\Lenovo\AppData\Roaming\Typora\typora-user-images\image-20261204213718367.png)

#### 一、为什么必须分片

不是"为了分片而分片"，而是长度前缀帧格式的硬约束：单帧 body 上限 2 MiB（`protocol.md` §2）。几百 MB 的视频塞不进一帧。分片同时带来三个免费好处：失败只丢一片、进度可精确统计、服务端逐片校验。

片长固定 1 MiB（`uploadmanager.cpp:9` 与服务端 `uploadhandler.cpp:23` 的默认值一致），留 1 MiB 余量给 JSON 头和协议开销。`chunkTotal = ceil(size / chunkSize)`，两端各算一遍必须对得上。

#### 二、INIT：任务的唯一身份与续传判定

客户端发 `file / size / chunkSize / title / category`，服务端做四件事（`uploadhandler.cpp:62-154`）：

1. **校验**：文件名、大小、chunkSize 合法；分类必须在白名单（`:83`，不选分类直接拒收）；磁盘剩余 < 2 GiB 拒收（`:90`）。
2. **查续传**（`:99-119`）：按 `uid + file_name + total_size + status=0 + 24小时内` 查最近一条未完成任务。命中就复用它的 `uploadId` 和 `chunkDone`，回包直接告诉客户端从哪继续。
3. **建任务**：UUID 去括号当 uploadId，INSERT `upload_task`，建 `/var/media/raw/<uploadId>/`。
4. **回包**：`{uploadId, chunkTotal, chunkDone}`。

这是断点续传的第一根支柱：判定键是"同用户 + 同名 + 同大小"，不是内容哈希。

#### 三、CHUNK：全项目唯一的二进制 body

普通命令 body 是纯 JSON，但 1 MiB 二进制放进 JSON 要 base64 膨胀 33%。项目为分片开了特例：

```text
帧头 6B:  len(4B) | cmd=0x0041(2B)
body:     {"uploadId":"...","index":0,"size":1048576}\n<原始字节...>
                    ↑ JSON 头        ↑ 换行分隔   ↑ 裸二进制
```

客户端 `netclient.cpp:293-305` 拼这个 body；服务端 `headOf()` 按第一个 `\n` 切，router 对这条命令跳过整体 JSON 校验。三个关键校验：

- `payload.size() != declaredSize` → 回 `1001`，宁可拒收也不写坏文件（`:177`）。
- **会话身份复用**（`:158-164`）：分片在登录后的同一条连接上发，只要 `session->isAuthed()` 就直接取 `session->uid()`，不必每片重带 token。
- 查询强制带 `upload_id + uid + status=0`（`:184-189`），改 uploadId 盗传别人的任务会被拒。

合法的一片写为 `<uploadId>/<index>.part` 独立小文件，然后 `chunk_done + 1`。写独立文件而非追加写同一个文件，让幂等和乱序判断变得极简单。

服务端对 `index` 的处理是三分支状态机：

![image-20261204213050446](C:\Users\Lenovo\AppData\Roaming\Typora\typora-user-images\image-20261204213050446.png)

#### 四、断点续传怎么真正闭环

把两端连起来看，续传靠三个环节闭环：

1. **客户端本地不持久化 uploadId**：`addFiles()` 每次新建 Task（`uploadmanager.cpp:44-52`），没有读盘恢复。所以"关掉软件再打开"这个场景下，客户端根本不知道传到哪——它只是重新发一次 INIT。
2. **服务端认出同名同大小**：INIT 命中旧任务，回包带上 `chunkDone`。
3. **客户端从游标处继续**：`onInited()` 把 `sentBytes = chunkDone × 1MiB`（`:118`），`sendNextChunk()` 里 `file.seek(chunkDone × 1MiB)` 从断电位置读（`:146`）。

智能全在服务端。代价是续传键是文件名+大小而非内容哈希：改了内容但同名同大小会误续传。

#### 五、FINISH：合并、校验、归档

收到 FINISH 后服务端按顺序做完一整套动作（`uploadhandler.cpp:238-379`）：

1. **收齐检查**：`chunkDone != chunkTotal` 拒绝（`:272`）。
2. **顺序合并**：`0.part` 到 `N-1.part` 依次写入 `<uploadId>.<ext>`（`:289-302`）。
3. **大小校验**：合并后实际字节数必须等于声明的 `totalSize`，不符删文件报错（`:305-312`）。
4. **入库 + 归档**：INSERT `video(status=0)` → rename 到 `/var/media/<category>/<vid>.<ext>`。当前版本特意用 `categories::sourceDir()` 让分类文件夹在磁盘上真实存在（`:332-337`）；跨文件系统 rename 失败则退化成 copy+remove（`:341-351`）→ 回填 `raw_path`。
5. **收尾**：`upload_task.status=1` → 递归删分片目录（`:359-365`）→ `Transcoder::enqueue()` → **立即回包 `vid`**，不等 ffmpeg。

当前版本新增的 `precise` 参数（`:369`）：客户端从设置 `live/precise` 读取并放进 FINISH body（`netclient.cpp:312-315`），服务端据此决定转码走 `-c copy` 还是重编码每 2 秒打关键帧——这直接决定后续 HLS seek 的精度。

### nginx-rtmp 拉流与推流

三条通道彼此独立：**RTMPS 推音视频进 nginx（1936，stunnel 终结 TLS 后转 1935）、HTTP 拉 HLS 切片（80/443）、WebSocket 推房间状态（8082）**。nginx-rtmp 夹在中间做转封装和切片。

![image-20261204200711114](C:\Users\Lenovo\AppData\Roaming\Typora\typora-user-images\image-20261204200711114.png)

#### 一、推流端：采集 → 编码 → FLV 封装 → RTMPS

主播端在 `LiveWindow` 里开摄像头/桌面采集（`PicInPic_Read`）和麦克风 PCM（`Audio_Read`），由 `SaveVideoFileThread` 完成编码和推流。

网络目标强制用 FLV 封装（`savevideofilethread.cpp:352-361`）：

```cpp
const bool isNetworkTarget = lower.startsWith("rtmp://")
        || lower.startsWith("rtmps://") || lower.startsWith("rtmpt://");
if (isNetworkTarget)
    avformat_alloc_output_context2(&m_oc, nullptr, "flv", target.constData());
```

因为 RTMP 协议承载的就是 FLV tag（音视频数据被切成 FLV 的 Video/Audio Tag 传输），所以封装格式必须选 flv。本地录像则按文件后缀自动推断（通常是 MP4）。

写帧用 `av_interleaved_write_frame()`（`:755`），而不是 `av_write_frame()`——前者会按 DTS 排序，保证音视频交错正确。还有个时间基的坑（`:749-752`）：`avformat_write_header()` 会把 FLV 的 `st->time_base` 改成 1/1000，所以算"下一帧目标时间"必须用 `av_rescale_q(next_pts, c->time_base, {1,1000})`，直接用 `st->time_base` 会算错。

一次性推流凭证的完整链路：

1. **登录即签发**（`authhandler.cpp:59-104`）：`issuePushTicket(uid)` 生成随机流名 `u<uid>_<8位hex>` + 随机 `pushToken`(32hex)，写入 `push_ticket` 表，`expire_at = NOW() + INTERVAL ? MINUTE`（默认 10 分钟，配置项 `live/pushTicketMinutes`）。
2. **登录回包下发**（`:242-248`）：`pushStream / pushToken / pushExpireAt / pushUrl` 四个字段塞进登录响应，客户端 `NetClient::onFrame()` 存进 `UserInfo`（`netclient.cpp:437-440`）。
3. **推流地址**：`pushUrl = rtmps://<host>:1936/live/<pushStream>__<pushToken>`。stunnel 在 1936 终结 TLS，转发到本机 1935 给 nginx（nginx 的 rtmp 模块编译时没启用 ssl，所以配置里只有 `listen 1935`）。
4. **每次开播前换票**（`videomenu.cpp:603-608`）：点开播先调 `refreshPushTicket()` 发 `C2S_PUSH_TICKET`，因为上一场的票据已经 `used=1`。刷新是异步的，代码用 `m_pendingLiveStudio` 记住"待开窗"，等 `pushTicketRefreshed` 回来再开窗，避免拿到作废地址（`videomenu.cpp:841-853`）。
5. **编码推流**（`savevideofilethread.cpp:352-376,436`）：识别 `rtmp://`/`rtmps://` 前缀 → 强制 flv 封装 → 设置 `AVFMT_FLAG_FLUSH_PACKETS` 降低延迟 → `avio_open2` 时对 rtmps 设 `tls_verify=0`（自签证书）和 5 秒 `rw_timeout`。

token 之所以塞进流名而不是 `?token=`，是因为本机 nginx-rtmp 的 `on_publish` 回调不转发客户端 args，回调里只能拿到流名。

![image-20261204211339962](C:\Users\Lenovo\AppData\Roaming\Typora\typora-user-images\image-20261204211339962.png)

#### 二、推流鉴权：nginx 回调本机 8081

nginx 作为 RTMP 流媒体服务器负责收流，但"要不要允许这条流进来"交给本机 8081 端口的 MediaServer（业务应用）来判断。

**1. nginx 配置的两行回调**

```nginx
on_publish      http://127.0.0.1:8081/publish;
on_publish_done http://127.0.0.1:8081/unpublish;
```

这是 nginx-rtmp-module 的指令：

- **`on_publish`**：当有主播向 nginx 发起推流（publish）时触发。nginx 会**先挂起、不立即收流**，同步向这个 URL 发一个 HTTP POST 请求。返回 **2xx** 才真正开始接收这条流；返回非 2xx（如 403）或超时，直接拒绝推流。
- **`on_publish_done`**：推流结束（主播断开）时触发，通知业务层"这条流下线了"。

所以本质是：**nginx 在收流前先问一句"这个主播合法吗？"，合法才收。**

**2. 回调由 MediaServer 的 AuthHttp 处理**

MediaServer 是自己写的 C++/Qt 应用，里面有个手写的最简 HTTP 服务 `AuthHttp`，内部用 `QTcpServer` 监听 8081 接 nginx 的回调。

**3. `AuthHttp::handleSocket()` 的实现细节**

**(a) 只绑回环地址（`authhttp.cpp:38`）**

```cpp
listen(QHostAddress::LocalHost, port);
```

只监听 `127.0.0.1:8081`，不监听 `0.0.0.0`。这意味着**只有本机进程（也就是 nginx）能访问这个鉴权接口**，外网/局域网都连不进来。这是关键防线——防止别人绕过 nginx 直接伪造一个"鉴权通过"的回调。

**(b) 一次性票据校验**

密钥不再硬编码：流名 `u<uid>_<8hex>` 随机、token 32hex 随机，客户端只保存服务端下发的 `pushUrl`，`config.ini` 里不再有 `publishKey` 明文（旧笔记的"推流 key 不对"排障项已经过时）。

校验顺序（`authhttp.cpp:106-177`）：按 `__` 拆出流名和 token → 查 `push_ticket` 表 → `used=0` 且 `expire_at > NOW()` → `crypto::safeEquals(token, storedToken)` 常量时间比对 → 原子占位 `UPDATE push_ticket SET used=1, used_at=NOW() WHERE stream_name=? AND used=0`，`numRowsAffected()!=1` 就 403（`:157-168`）。同一张票被两次推流同时使用时只有一个能过。

房间名用完整发布名（`:172-175`）：HLS 是按完整流名落盘的，所以 `LiveRegistry::publishStarted(name)` 必须存含 `__token` 的名字，否则列表里拼出的 `/live-hls/<name>.m3u8` 会 404。展示层的标题/主播另从 uid 解析。

![image-20261204211636901](C:\Users\Lenovo\AppData\Roaming\Typora\typora-user-images\image-20261204211636901.png)

**(c) 手动解析 HTTP**

因为不想引入 HTTP 库，就手写解析：

- 一直收数据，直到遇到 `\r\n\r\n`（header 结束标志）；
- 按 `Content-Length` 继续收 body 直到收全；
- 从 URL query（GET 风格）或 form body（`application/x-www-form-urlencoded`）里取 `name` 参数。nginx 默认用 POST 发回调，但代码两种都兼容；
- 设 **5 秒超时**，超时没收到完整请求就断开，防止半开连接（连上但不发数据的连接）堆积把服务拖垮。

**(d) `on_publish_done` 的下线处理**

推流断开时 nginx 回调 `/unpublish`，AuthHttp 调用 `publishStopped(name)`，把房间从 `LiveRegistry`（在线直播登记表）里移除。这样业务层能实时知道谁在播、谁下播了。

**4. 架构上的意义**

> "把鉴权外包给本机应用"的模式很常见：nginx 负责高性能转发，业务判断交给熟悉数据库的应用层，用 HTTP 状态码做简单协议。

- **nginx 的强项**是高性能的 RTMP 收流/转发，但它不擅长（也不该）直接查数据库、做复杂业务逻辑；
- **业务应用（MediaServer）** 熟悉自己的数据库、用户体系，由它来做"允不允许推流"的判断；
- 两者之间用**最简单的 HTTP 协议 + 状态码**通信：200 = 放行，非 200 = 拒绝。

这是一种很经典的**分工架构**：流媒体服务器管"流量"，应用服务器管"逻辑"，中间用轻量 HTTP 回调粘合。类似的还有 nginx 的 `auth_request` 模块做 HTTP 鉴权、各种 CDN 的回源鉴权回调等。

简单说：**主播推流 → nginx 先问本机 8081"这人合法吗" → 8081 拿流名里的 token 查 `push_ticket` 表，票据有效且未使用才回 200（并原子置 `used=1`）→ nginx 才收流；下播时再回调通知。** 这段设计巧在回环绑定 + 一次性票据 + HTTP 状态码，把鉴权做得很轻、也很难伪造。

![image-20261204200816457](C:\Users\Lenovo\AppData\Roaming\Typora\typora-user-images\image-20261204200816457.png)

#### 三、nginx 收到流后：一路进、三路出

`application live` 的配置（`nginx.conf:15-28`）让同一条推流同时做三件事：

![image-20261204200944379](C:\Users\Lenovo\AppData\Roaming\Typora\typora-user-images\image-20261204200944379.png)

配置对应关系：

- `live on`：允许一个流被多个观众同时拉（一对多分发）。
- `hls on + hls_fragment 3 + hls_playlist_length 30`：每 3 秒切一片，播放列表保留 30 秒（10 片）滑动窗口，正是前面 HLS 讲的直播模式。
- `record all + record_unique on`：录制成独立文件存 `/var/media/live`，供回放或归档。
- `on_publish/on_publish_done`：把"有人开播/停播"事件送给应用层。

#### 四、拉流端：观众怎么看到画面

拉流完全不经过 nginx-rtmp 的 RTMP 端口，走的是普通 HTTP：

```nginx
location /live-hls/ { alias /var/media/livehls/; add_header Cache-Control no-cache; }
```

`hlsUrl` 由 `videohandler.cpp:452` 拼出来：`base + "/live-hls/" + name + ".m3u8"`，其中 `base` 来自配置的 `media/publicBase`——不用 `request.host`，和项目里分享链接的规则一致。`LivePushServer` 的 `onRoomStarted()` 也用同样的规则拼 hlsUrl（`livepushserver.cpp:134-135`），两处必须保持一致，否则 WS 推给观众的链接和列表里的对不上。

观众拉到 m3u8 后，用的就是前面讲过的同一套 `VideoPlayer`：`avformat_open_input()` 里 FFmpeg 的 hls demuxer 自动处理分片下载和拼接，`rw_timeout=500000`、假 EOF 阈值 40 次、`interrupt_callback` 那套逻辑对直播同样生效。也就是说点播和直播复用同一个播放器，这是这个项目架构上最省事的地方。

`Cache-Control: no-cache` 是直播特有的：点播切片可以放心缓存，直播列表每 3 秒变一次，必须让客户端每次重新 GET。

#### 五、房间状态：谁在播、几个人看

这只是"发现直播"的问题，和音视频传输完全解耦：

- `LiveRegistry`（内存表）维护房间：`publishStarted/Stopped` 由 8081 回调写入，`join/leave` 维护 viewers 计数（`videohandler.cpp:478,506`）。
- 拉列表：`C2S_LIVE_LIST` 命令从 `LiveRegistry::snapshot()` 取房间，带 `status=live`、`hlsUrl`、`viewers` 等字段。
- 主动推送：`LivePushServer` 在 8082 开 WebSocket（`/ws/live`），客户端连上立刻收到 `snapshot` 全量快照，之后收到 `live_started / live_stopped / viewers` 增量事件（25 秒一次 ping 保活）。这样直播广场不用轮询就能实时更新。

这就是三条通道的完整分工：RTMP 推音视频、HTTP 拉切片、WebSocket 推房间事件。

**当前遗留风险**：拉流 URL 无鉴权（谁拿到 m3u8 都能看）；WebSocket 的 `?token=` 客户端发了但服务端不验（协议文档已注明"不做鉴权校验"）；`tls_verify=0` 用自签证书；HLS 直播端到端延迟约 10–30 秒。

### OpenCV 捕获

> 待补充。

### MySQL 参数化与事务

> 待补充。

### 密码学

> 待补充：口令 `SHA-256(phone:password)` 摘要、PBKDF2-HMAC-SHA256 加盐落库、`session_token` 有效期、推流票据的 `safeEquals` 常量时间比对。
