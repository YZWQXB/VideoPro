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

几个容易踩的坑：长度字段的语义两端必须逐字节一致（`len = body.size()+2`，**不含自己那 4 字节**，一帧总长 = `4 + len`）；大端用显式移位，不依赖平台字节序；`hasError()` 非空时 `feed()` 直接返回空，重连要调 `reset()` 清缓冲和错误；二进制 body 不能过 JSON 序列化（上传分片用 `encodeRawFrame()` 直接拼字节）；外层也不能用 `\n` 当分隔符，因为业务 JSON 和分片体里都可能出现 `\n`。

测试覆盖见 `tests/protocol_test/tst_protocol.cpp`：单次一帧、一次两帧（粘包）、`left(3)+mid(3,4)+剩余`（半包分三次到）、`len=1` 与 `len=0x7FFFFFFF`（非法长度），外加空 body 的登出帧。这几个用例就是最小回归集。

### 二进制协议设计

**为什么不用 JSON-over-HTTP？**

- 分片上传是硬约束：单帧 body 上限 2 MiB，1 MiB 二进制放进 JSON 要 base64 膨胀 33%；自研帧让二进制直接当 body，头里只放元数据。
- Qt 5 没有内置 HTTP Server（`QHttpServer` 到 Qt 6.4 才有），`QTcpServer` + `FrameDecoder` 比塞第三方 Web 框架轻。
- 22 条命令固定编号，`dispatch()` 直接查表；响应码 = 请求码 `| 0x8000`，不用维护两张映射表。

注意加密是传输层的独立选择：换成 HTTP 并不会自动变安全。项目目前 TCP 9000 业务链路仍是明文，推流则走了 RTMPS。

先纠正一个前提：项目并不是"不用 JSON"，而是"不用 HTTP 当传输层"。业务体绝大多数仍是 UTF-8 JSON，只有传输分帧和路由命令换成了自研二进制头；唯一例外是上传分片 `C2S_UPLOAD_CHUNK` 的 body 为 `JSON头 + \n + 原始字节`。媒体分发（HLS、封面、推流、鉴权、直播状态）本来就是 HTTP/RTMP/WebSocket 协议，项目只是把**控制面**独立出来了。性能不是主因——内网小并发下 JSON 解析不是瓶颈，2 MiB 上限更多是防内存炸弹。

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

初始化顺序是固定的，跳步就会在 `open2` 或读包时失败（`videoplayer.cpp:76-377`）：`avformat_alloc_context()` → 设置中断回调和 0.5s 超时 → `avformat_open_input()` → `avformat_find_stream_info()` → `find_stream_index()` → `avcodec_find_decoder/open2()` → 建两个队列、开 SDL 音频设备、起视频线程 → 进入 `av_read_frame()` 循环。任何一步失败都会直接返回，不会带病播放。`avformat_find_stream_info()` 会试探性读若干包来确定真实编码参数，HLS 下尤其不能省；音频索引允许为 -1（纯视频），`SDL_PauseAudioDevice(dev, 0)` 一调用回调线程就开始向声卡要数据，所以队列必须先建好。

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

两级缓冲的层级要分清：`audioq` 装压缩的 `AVPacket`（读线程写、`audio_decode_frame()` 读），`audio_buf` 装已解码 PCM（`audio_buf_index/size` 游标），`stream` 是 SDL 设备缓冲。SDL 用"拉"模型：设备线程按采样率匀速消费，缓冲快空就回调你填 `len` 字节，填不满就 underrun（杂音/卡顿）。本项目**没有独立的音频解码线程**——SDL 的设备线程就是音频解码线程；视频那边才是自己 `SDL_CreateThread(video_thread)` 主动取包。

#### 4. seek 为什么这么绕

`seek()` 只置 `seek_pos/seek_req`；中断回调立刻打断阻塞中的 `av_read_frame()`；`av_rescale_q()` 把微秒换成流的 time_base，`AVSEEK_FLAG_BACKWARD` 落到目标前的关键帧；然后清两个队列、往队列塞 `FLUSH` 包触发 `avcodec_flush_buffers()`，并把 `audio_clock` 和 `video_clock` **一起**对齐到 `seek_pos`。少清一个时钟，后跳时视频就要干等音频追上来。最后再用 `seek_flag_video` 丢掉关键帧到目标时间之间的帧。

#### 5. 收尾顺序

`quit=1` → 中断回调打断阻塞 IO → 清队列 → 等视频线程结束 → `avcodec_close()` → `avformat_close_input()` → `readThreadFinished=true`。`stop(true)` 用 `while (!readThreadFinished) SDL_Delay(10)` 忙等，属于已知技术债。

**版本提醒**：这份代码用的是 FFmpeg 4.2 的老 API（`avcodec_decode_video2/audio4`、`av_free_packet`、`avpicture_fill`）。新版应换成 `avcodec_send_packet()` + `avcodec_receive_frame()`、`av_packet_unref()`、`av_image_fill_arrays()`。概念流程不变，但一次 decode 调用不再保证出一帧，"发送-接收"模型把 B 帧延迟显式化了。



### 音视频同步

音视频同步的本质是：**两条独立的解码链路，必须对齐到同一个时间轴**。可选方案有三种——以音频为主时钟、以视频为主时钟、以外部系统时钟为主时钟。VideoPro 选的是最经典的**音频主时钟**：声卡按采样率匀速消费，节奏最稳；视频帧则通过"等"来追音频。

注意这里说的是两个**时钟变量**（`double` 类型的微秒数值），不是定时器；唯一的周期驱动是 SDL 设备线程，Dialog 的 500ms 定时器只刷新进度条，不参与同步。

**等待方向不能记反**：唯一的等待在视频线程里（`video_pts > audio_pts` 就睡 5ms），音频线程从不读 `video_clock`。不是"音频等视频"，也不是"同步好了才播放"——播放一直在跑，视频帧是逐帧被 gate 的，音频队列为空时直接跳过比较。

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

这套实现的局限：`audio_clock` 是解码时刻而非实际播出时刻；没有丢帧/追帧策略，低性能设备上会持续音画不同步；没有独立显示定时器和帧队列，解出一帧就显示。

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

项目里有**四处**这个模型，判断标准就三件事：有缓冲队列、有生产/消费两端、有"队列空/满怎么办"的策略。最标准、最能体现教科书语义的是 `PacketQueue`。

#### 1. 最标准的体现：`PacketQueue`（`VideoPro/PackQueue.cpp`）

**共享缓冲区**：链表队列 `first_pkt/last_pkt` + 计数 `nb_packets/size`，两个实例：`videoq` 和 `audioq`。

**互斥与同步**：`SDL_mutex` 保护所有队列操作，`SDL_cond` 解决"空队列消费者怎么办"：

```cpp
// 生产者 packet_queue_put()
SDL_LockMutex(queue->mutex);
... 尾插、nb_packets++、size += packet->size ...
SDL_CondSignal(queue->cond);   // 唤醒等待的消费者
SDL_UnlockMutex(queue->mutex);

// 消费者 packet_queue_get()
SDL_LockMutex(queue->mutex);
while (1) {
    pkt_list = queue->first_pkt;
    if (pkt_list != NULL) { ...取出、出队、break... }
    else if (block == 0) { ret = 0; break; }   // 非阻塞：空就返回
    else SDL_CondWait(queue->cond, queue->mutex); // 阻塞：睡到被 Signal
}
SDL_UnlockMutex(queue->mutex);
```

注意用的是 **`while(1)` 循环 + `CondWait`**，不是 `if` 一次判断——条件变量可能虚假唤醒，或被唤醒时又被别的消费者抢走包，必须重新检查。这是这块代码最值得学的细节。

**有界缓冲与背压**：读线程 `VideoPlayer::run()`（`:508-522`）检查 `queue->size`，超过 `MAX_AUDIO_SIZE`(512KB) / `MAX_VIDEO_SIZE`(4MB) 就 `SDL_Delay(10)` 暂停生产。不让生产者无限跑，避免内存堆积，同时让读线程多停在可响应 seek 的轮询点。

三个角色分工：

| 角色 | 代码位置 | 行为 |
| :--- | :--- | :--- |
| 生产者 | `videoplayer.cpp:579-632` | `av_read_frame()` 按 `stream_index` 分入 `videoq`/`audioq`，其他流直接释放 |
| 消费者 A | `:124` | 视频线程 `packet_queue_get(videoq, 0)` **非阻塞**，取不到就等音频时钟/暂停判断 |
| 消费者 B | `:786` 起 | SDL 音频回调里 `audio_decode_frame()` → `packet_queue_get(audioq, 1)` **阻塞**，声卡缺数据就睡在条件变量上 |

还有两个支撑细节：`put()` 里先 `av_dup_packet()` **深拷贝**（生产者解包后能复用同一个 `AVPacket`）；seek 时 `packet_queue_flush()` 清空队列再塞一个 `FLUSH_DATA` 哨兵包进解码器——用队列传"控制命令"，是生产者消费者模型的经典用法。

#### 2. 另外三处是同一模型的变体

- **`FrameDecoder::feed()`**（`shared/protocol/protocol.cpp`）：TCP 字节是生产，`frames` 数组是消费，缓冲 `m_buf` 是共享区。单线程调用，所以不需要锁，靠"半包留缓冲、粘包一次返回多帧"实现流量整形。
- **`Transcoder`**（`MediaServer/service/transcoder.cpp:44-92`）：`enqueue()` 生产任务进 `m_queue`，`m_running` 标志做"单飞"——一次只跑一个 ffmpeg，`onFinish/onTimeout` 里 `dequeue()` 下一个（`:177-178`）。没有独立消费线程，靠 QProcess 完成回调驱动，属于**串行消费版**。
- **`UploadManager`**（`VideoPro/net/uploadmanager.cpp:35-101`）：`addFiles()` 把任务 append 进 `m_tasks`（还做了同路径去重），`startNext()` 挑 `Waiting` 项消费；每片 ACK 回来推进 `chunkDone` 才发下一片——**ACK 驱动的状态机版**，天然限速、天然支持断点续传。

四处的同步手段不同：PacketQueue 用条件变量、FrameDecoder 用缓冲累积、Transcoder 用单飞标志、UploadManager 用 ACK——策略不同，模型相同。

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

- `index < chunkDone`：幂等成功，不重写，回当前进度（客户端超时重发同一片不会写乱文件）；
- `index == chunkDone`：合法，落盘 `<index>.part`，`chunk_done + 1`；
- `index > chunkDone` 或 `index >= chunkTotal`：回 `1004 序号不连续，期望 N`。

服务端**拒绝乱序、只允许严格连续**，牺牲了并行上传（不能同时发第 5、6、7 片），换来"一个计数器就能表达全部进度"——不需要 bitmap、不需要合并时排序、不需要处理空洞。教学项目里这个简化非常划算。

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

#### 六、上传阶段不涉及编解码

视频文件本身就是编码好的数据（拍摄时由手机编码成 H.264/AAC 再封装进 MP4）。所谓"上传视频"就是把文件当普通字节流搬过去：`uploadmanager.cpp:146-147` 只是 `file.seek()` + `file.read()`，服务端也只是把 `.part` 按顺序 `write()` 拼回去，**不解码也不编码**。编码只发生在两个场景：拍摄时（项目外）和直播推流时（`SaveVideoFileThread` 现场采集编码成 FLV 推出去）。而服务端转码是上传完成后的独立阶段：默认 `-c copy` 连解码都不做，`precise=true` 才先解码再重编码打关键帧。播放时才解码还原成像素和 PCM。

一句话总结：**分片把不可靠的大传输变成可确认的小传输，断点续传把"进度"集中成服务端一个整数 `chunk_done`；幂等靠 `index < done` 分支，连续性靠 `index > done` 拒绝，合并靠大小校验兜底。**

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

断流重连有宽限：票据已 `used=1` 但仍在 `live/reconnectGraceMinutes`（默认 5 分钟）内，且没有同流名推流在进行，就允许恢复，避免网络抖动导致主播反复换票。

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

**切片落盘与清理**，这是容易搞混的一块：

| 产物 | 路径 | 谁删 |
| :--- | :--- | :--- |
| HLS 切片 + m3u8 | `/var/media/livehls/`（`hls_path`，`nginx.conf:18`） | nginx-rtmp 的 `hls_cleanup`（默认 on），每切新片就删超出 30 秒窗口的旧 `.ts` |
| 录像 flv | `/var/media/live/`（`record_path`） | 项目代码 `main.cpp:227-249` 的 QTimer，每小时扫、默认保留 7 天，走 `cleanupRecordings()`（`recordcleaner.cpp:10-65`） |
| 点播切片 | `/var/media/hls/<分类>/<vid>/` | `deploy/cleanup-orphans.sh`，默认只报告，加 `--delete` 才删孤儿目录 |

HLS 切片的滚动删除是**事件驱动**（片来了才删），不是定时器扫描；项目代码里没有任何删除 `livehls` 切片的函数。主播停播时最后 10 片 + m3u8 会留在目录里供回看，下次流名随机不会复用，这些残留只能靠人工/外部脚本清——这是当前的清理缺口。另有运维子命令 `videopro --cleanup-records [--dry-run] [--json]` 不启动服务也能清录像（`main.cpp:33-69`）。

`docs/deploy.md:80` 仍写着 `hls_path /var/media/hls`，与 `nginx.conf:18` 的 `/var/media/livehls` 不符；`:126` 排障表还留着"流名必须是 `<uid>_<publishKey>`"的旧说法，均以 `nginx.conf` 实际配置为准。

#### 四、拉流端：观众怎么看到画面

拉流完全不经过 nginx-rtmp 的 RTMP 端口，走的是普通 HTTP/HTTPS：

```nginx
location /live-hls/ { alias /var/media/livehls/; add_header Cache-Control no-cache; }
```

`hlsUrl` 由 `videohandler.cpp:452` 拼出来：`base + "/live-hls/" + name + ".m3u8"`，其中 `base` 来自配置的 `media/publicBase`——不用 `request.host`，和项目里分享链接的规则一致。`LivePushServer` 的 `onRoomStarted()` 也用同样的规则拼 hlsUrl（`livepushserver.cpp:167-168`），两处必须保持一致，否则 WS 推给观众的链接和列表里的对不上。

观众拉到 m3u8 后，用的就是前面讲过的同一套 `VideoPlayer`：`avformat_open_input()` 里 FFmpeg 的 hls demuxer 自动处理分片下载和拼接，`rw_timeout=500000`、假 EOF 阈值 40 次、`interrupt_callback` 那套逻辑对直播同样生效。也就是说点播和直播复用同一个播放器，这是这个项目架构上最省事的地方。

`Cache-Control: no-cache` 是直播特有的：点播切片可以放心缓存，直播列表每 3 秒变一次，必须让客户端每次重新 GET。

**拉流的协议是 HTTPS**（`config.ini.example:27` 的 `publicBase=https://192.168.81.130`，nginx 同时监听 80 和 443 ssl）。数据库里只存相对路径，返回给客户端前由 `socialhandler.cpp:18-22` 的 `withBase()` 拼上 `publicBase`。播放器对 `https://` 设了 `tls_verify=0`（`videoplayer.cpp:316-318`，自签证书过不了标准校验）和 10 秒超时——所以是"加密但不防中间人"。三处例外要分清：**封面图走 HTTP**（`coverBase=http://...`，Qt 5.12 Windows 版没编 OpenSSL，`QImage` 拉 https 会报 `TLS initialization failed`）；**业务 TCP 9000 和 WS 8082 是独立链路**，不走拉流 HTTPS；**电视源**的 m3u8 走本机 nginx 反代，分片若是绝对 URL 可能还是 http。

#### 五、房间状态：谁在播、几个人看

这只是"发现直播"的问题，和音视频传输完全解耦：

- `LiveRegistry`（内存表）维护房间：`publishStarted/Stopped` 由 8081 回调写入，`join/leave` 维护 viewers 计数（`videohandler.cpp:478,506`）。
- 拉列表：`C2S_LIVE_LIST` 命令从 `LiveRegistry::snapshot()` 取房间，带 `status=live`、`hlsUrl`、`viewers` 等字段；查列表本身不验 token，`LIVE_JOIN/LEAVE` 验 token。
- 主动推送：`LivePushServer` 在 8082 开 WebSocket（`/ws/live`），客户端连上立刻收到 `snapshot` 全量快照，之后收到 `live_started / live_stopped / viewers` 增量事件（25 秒一次 ping 保活）。这样直播广场不用轮询就能实时更新。用的是 QtWebSockets（早先手写 RFC6455 子集，已替换）。

这就是三条通道的完整分工：RTMP 推音视频、HTTP 拉切片、WebSocket 推房间事件。

**多路直播的资源开销**：服务端没有"每路直播一个进程"，nginx 只有 `application live` 一个入口，靠流名区分；`LiveRegistry` 是一张纯内存 `QHash`（`liveregistry.h:62`），每房间几百字节。真正随路数线性增长的是 nginx 的 HLS writer（连接 + 攒片缓冲）；切片和录像占的是**磁盘**不是内存。服务端不转码直播流，CPU 很轻，瓶颈顺序是**磁盘空间 > 上行带宽 > nginx 连接数 > 内存**。两个扩展性短板：WS 是**全量广播**（`livepushserver.cpp:120-145`，事件发给所有人，不按房间订阅）；HLS 天然 10–30 秒延迟（3 秒片 × 10 片窗口），与路数无关。

#### 六、SRS 是什么（选型参考）

SRS = Simple Realtime Server，国产开源流媒体服务器（MIT 许可），和 nginx-rtmp 是同一层的竞品——独立 C++ 程序，开箱即用，只干流媒体这一件事。它把本项目靠手写代码解决的问题做成了内置能力：**原生 RTMPS**（不需要 stunnel）、推流 token 机制、LL-HLS / HTTP-FLV / WebRTC 低延迟分发、HTTP API 与监控、Edge/Forward 集群。当前稳定版 6.0（2024-12，代号 Hang），7.0 开发中（单线程架构、WebRTC 增强、原生 RTMPS 与推流 token），8.0 dev 加入原生 Windows 支持。

对项目的判断：**继续做学习版不建议换**——现在的 nginx-rtmp + 手写回调 + FFmpeg 播放器恰好把 HLS 切片、推流鉴权、分帧、同步这些机制暴露出来，换成 SRS 等于封装成配置项，学习价值下降。**要低延迟或对外服务**则 SRS 最省事，且客户端改动很小：主播端照旧推 RTMP(S)，观众端把 HLS URL 换成 HTTP-FLV 或 WebRTC 地址，`VideoPlayer` 的解封装/解码/同步逻辑基本不用动（FFmpeg 支持 http-flv）。

### OpenCV 捕获

主播端的采集分两条链路：**视频**由 `PicInPic_Read` 用 OpenCV `VideoCapture` 抓摄像头、Qt `grabWindow` 抓桌面；**音频**由 `Audio_Read` 用 Qt `QAudioInput` 采麦克风。两者都把采集到的裸数据交给 `SaveVideoFileThread` 编码推流。参数统一定义在 `live/common.h`。

#### 一、采集参数（`live/common.h`）

| 宏 | 值 | 含义 |
| :--- | :--- | :--- |
| `FRAME_RATE` | 15 | 视频采集帧率，定时器 `1000/FRAME_RATE` ≈ 66ms 一帧 |
| `VIDEO_WIDTH/HEIGHT` | 1280×720 | 直播输出分辨率，**必须为偶数**（YUV420P 要求） |
| `STREAM_PIX_FMT` | `AV_PIX_FMT_YUV420P` | 编码器输入像素格式 |
| `_DEF_VIDEO_BITRATE_RATE` | 1500000 | 视频码率 1.5 Mbps |
| `AUDIO_SAMPLE_RATE` | 44100 | 音频采样率 |
| `AUDIO_CHANNEL_COUNT` | 2 | 双声道 |
| `AUDIO_INTERVAL_MS` | 20 | 音频定时取帧间隔（ms） |
| `AAC_FRAME_SAMPLES` | 1024 | AAC 每帧固定采样点数，44.1kHz 下约 23.2ms |
| `AUDIO_BIT_RATE` | 64000 | 音频码率 64 kbps |

音频定时器取 20ms 而略快于 23.2ms，靠 `m_pending` 按整帧切分保证每次投递的都是完整 1024 采样点。

#### 二、视频采集：一帧供四处使用（`picinpic_read.cpp`）

`PicInPic_Read` 的定时器**从构造起就一直跑**（`:16-20`），不再是"开摄像头才启动"——注释写明旧写法关掉摄像头会连桌面链路一起停，表现为桌面捕捉黑屏。`slot_getVideoFrame()`（`:87-138`）每个周期做四件事：

1. **桌面**（`:89-96`）：`m_desktopOn` 时 `QApplication::primaryScreen()->grabWindow(0)` 抓主屏，`fitToFrame()` 缩放，发 `SIG_sendDesktopFrame`。注意桌面是 Qt 抓屏，不是 OpenCV。
2. **摄像头**（`:98-114`）：`cv::VideoCapture::read()` 出 `cv::Mat`（BGR），`cvtColor(COLOR_BGR2RGB)` 后构造 `QImage`，再 `.copy()` 深拷贝——必须深拷贝，否则 `cv::Mat` 释放后图像悬空。发 `SIG_sendPicInPic` 给独立摄像头窗口。
3. **直播画面**（`:116-130`）：优先级是"桌面新帧 → 桌面上一帧（`m_lastDesktop`，抓取瞬时失败时复用避免闪黑）→ 摄像头 → `composeAwayFrame()`（黑屏 + '您的主播已离开~马上回来~'）"，发 `SIG_sendVideoFrame` 给预览。
4. **编码数据**（`:132-137`）：把直播画面经 `ImageToYuvBuffer()` 转成 YUV420P 裸数据，发 `SIG_sendVideoFrameData`。

`fitToFrame()`（`:158-177`）用 `KeepAspectRatioByExpanding` 等比铺满再居中裁剪，避免黑边，统一成 `Format_RGB32`。`ImageToYuvBuffer()`（`:203-258`）是关键的交接点：`sws_getContext(RGB24 → YUV420P)` + `sws_scale()` 转换，再用 `av_image_copy_to_buffer()` 把 Y/U/V 三平面**平铺到一块连续内存**，`av_malloc` 分配、**由接收方 `av_free`**；宽高非偶数直接返回 0。

三路图像信号走默认队列连接（跨到 UI 线程刷新预览），只有裸数据信号用 `Qt::DirectConnection` 直连编码线程——入队动作很轻，真正编码在 `SaveVideoFileThread::run()` 里做（`livewindow.cpp:62-66`）。

#### 三、音频采集：Qt 采集 + FFmpeg 重采样（`audio_read.cpp`）

`Audio_Read` 不用 OpenCV，走 Qt 多媒体：

- **格式**：`QAudioInput` 设 44.1kHz / 双声道 / 16 位小端，采样类型用 `SignedInt`（`:38-46`）——注释特别指出 PDF 里写的 `UnSignedInt` 是错的，16 位 PCM 是有符号补码，按无符号解析出来是噪声。设备不支持该格式时退到 `nearestFormat()`，由 `swr` 转回。
- **缓冲**：`setBufferSize(AUDIO_PCM_FRAME_BYTES * 8)` 留约 160ms 余量，定时器抖动时不会丢数据（`:102-104`）。
- **定时取帧**（`:158-199`）：每 20ms 把 `bytesReady()` 全部读进 `m_pending`，按 4096 字节（1024 采样 × 2 声道 × 2 字节）切帧发 `SIG_sendAudioFrameData`，零头留着；堆积超过 50 帧直接清空防异常。
- **重采样**（`:202-250`）：`swr_convert()` 把 s16 交织转成 `AV_SAMPLE_FMT_FLTP` 平面格式（前一半左声道、后一半右声道，共 8192 字节），`malloc` 的内存由编码线程释放。
- **静音也发帧**（`:180-187`）：`muted` 时投递等长的零数据而不是什么都不发——不发会让编码器音频时间轴停住、封装器等音频，整个直播卡住。
- **电平反馈**（`:223-247`）：顺手算峰值，按 `-60dB..0dB → 0..100` 映射发 `SIG_levelChanged`，主播靠进度条确认"有没有声音"；`LiveWindow` 另有 600ms 看门狗，连续 1.2 秒收不到电平就提示"无声音：检查设备/系统音量"（`livewindow.cpp:86-131`）。

音频裸数据同样用 `Qt::DirectConnection` 直连编码线程（`livewindow.cpp:133-135`）。

#### 四、为什么采集和编码分在两个对象

采集侧（`PicInPic_Read` / `Audio_Read`）只负责"拿到设备数据并统一格式"，不做任何编码；编码、FLV 封装、RTMPS 推流全在 `SaveVideoFileThread::run()`。这样摄像头/麦克风的定时取帧不会被编码阻塞，编码线程的重活也不占 UI 线程。这一层和前面 FFmpeg 章节的"读线程只解封装不解码"是同一种职责切分思路。

### MySQL 参数化与事务

它的核心不是"把输入转义一下"，而是让 SQL 的结构在编译期就固定，用户输入永远只能当数据填入占位符，没有机会变成语法。项目里 `authhandler.cpp:146` 的 `SELECT 1 FROM user WHERE nick = ? LIMIT 1` 就是典型：哪怕 nick 传 `' OR '1'='1`，数据库也只会找一个字面量叫这个的昵称。

![image-20261205184908897](C:\Users\Lenovo\AppData\Roaming\Typora\typora-user-images\image-20261205184908897.png)

项目里 17 处 SQL 全部走 `prepare + addBindValue`，审查文档专门确认过"未见字符串拼接进 SQL"（`code-review.md:15`）。在 Qt 里参数化就是三步：`prepare()` 发送带 `?` 的模板让 MySQL 预编译 → `addBindValue()` 按位置填值 → `exec()` 执行。几个容易误判的细节：

- **动态查询不是漏洞**：`videohandler.cpp:196-213` 的搜索确实在拼 `where` 字符串，但拼进去的只有代码写死的关键字（`AND v.title LIKE ?`、`AND v.category = ?`），用户传的 keyword 和 category 仍然走 `binds` 数组。这是"拼结构、绑值"的正确做法。
- **占位符的边界**：`?` 只能代表**值**，不能代表表名、列名、排序方向或 `IN` 的个数。所以 `IN` 列表那处（`:145-152`）是按 id 数量生成对应个数的 `?`，再逐个绑定。
- **`LIKE ?` 的 `%` 拼在值里**（`binds << "%" + keyword + "%"`），不是拼进 SQL。

#### 一、事务：项目里一条都没有

把整个仓库（含文档）搜了一遍，`transaction()` / `commit()` / `rollback()` **零匹配**——只找到 `perf-report.md:169` 提到 MySQL 配置项 `flush_log_at_trx_commit`。所以准确说法是：项目依赖 MySQL 的 autocommit，**每条语句自己就是一个隐式事务**，成功即提交、失败即回滚。

项目没显式用事务，是因为单条语句本身就能满足大部分场景，而且有更轻的替代手法：

![image-20261205185014589](C:\Users\Lenovo\AppData\Roaming\Typora\typora-user-images\image-20261205185014589.png)

![table2](E:\alt f1 快速截图\table2.png)

| 手法 | 代码 | 防的是什么 |
| :--- | :--- | :--- |
| **条件更新 + 影响行数** | `authhttp.cpp:192-196`：`UPDATE push_ticket SET used=1 ... WHERE stream_name=? AND used=0`，`numRowsAffected()!=1` 就 403 | 同一张票据被两次推流同时使用；条件写在 SQL 里，数据库保证只有一个 UPDATE 能改到行 |
| **唯一索引 + INSERT IGNORE** | `authhandler.cpp:169` 注册、`socialhandler.cpp:85` 收藏：靠唯一键挡重复，不"先查后插" | 并发重复注册/收藏；先查后插有 TOCTOU 竞态，唯一索引是数据库级最后防线 |
| **原子自增** | `videohandler.cpp:757`：`UPDATE video SET views = views + 1 WHERE id = ?` | 播放量丢失更新；改成"读出来 +1 再写回"，两个并发请求会互相覆盖 |

三者的共同点：**把并发判断下推给数据库，用一条语句完成"检查 + 修改"**。单条语句在 InnoDB 里就是一个隐式事务，执行期间持有行锁，别人插不进来。

#### 二、事务本身：ACID 与隔离级别

显式事务是把多条语句捆成一个原子单元：

```cpp
db.transaction();
// 多条 SQL
if (allOk) db.commit(); else db.rollback();
```

它保证 ACID：**A**tomicity（全成或全败）、**C**onsistency（约束不被破坏）、**I**solation（并发事务互不干扰，靠 MVCC + 行锁）、**D**urability（提交后落 redo log，崩溃可恢复）。

项目没用它的根本原因是 `Db` 单例只有一条连接（`db.h:11-12` 注释写明单线程事件循环、所有 handler 在主线程跑），没有并发事务交错的问题；加上上面三招把该挡的竞态都挡了，事务的边际收益不大。

#### 三、哪里本该用事务但没用

有两处是真实的"多步非原子"缺口：

- **`handleFinish`**（`uploadhandler.cpp:314-365`）：INSERT `video` → 文件 rename → `UPDATE video SET raw_path` → `UPDATE upload_task SET status=1` → 删分片目录。五步里任何一步失败，前面已提交的不会回滚。比如 rename 成功后 `fixPath` 失败，库里就留了一条 `raw_path` 指向旧位置的记录。注意文件系统操作无法和数据库共用一个事务——这是跨资源一致性问题，事务也救不了全部，只能靠补偿逻辑（失败时删记录/回滚文件）或状态机 + 重试。项目现在的兜底是返回错误码 + 24 小时任务过期 + 人工清理，属于"学习版够用"档。
- **`handleFavToggle`**（`socialhandler.cpp:74-93`）：DELETE 和 INSERT 两条语句，中间没有事务。若 INSERT 异常，用户收藏会"消失"。概率低但语义上确实不是原子的。

#### 四、补事务前必须先处理的坑

`db.cpp:51` 设了 `MYSQL_OPT_RECONNECT=1`（长时间空闲后自动重连，省掉人工重启）。**自动重连和显式事务是冲突的**：连接断开重连时 MySQL 会隐式提交未结束的事务，`rollback()` 就失效了。真要上事务，得先关掉自动重连（或改成"检测断线后整笔重做"），并在 `commit/rollback` 失败时按"结果未知"处理——不能盲目重试，否则 INSERT 类操作可能重复。

一句话区分两者：**参数化管"数据别变成代码"（安全），事务管"多步别半途而废"（一致性）**。

### SQLite本地缓存

客户端用 SQLite 做一个**离线本地媒体库**：扫描本地视频目录、记录元数据与观看进度，不依赖服务器和登录。实现集中在 `VideoPro/locallibrary.cpp`，配合 `scanthread.cpp` 做后台扫描。这是"本地缓存"和"服务端 MySQL"两套完全独立的存储——前者存客户端本机文件，后者存云端业务数据。

#### 一、库文件位置与建表（`locallibrary.cpp:16-47`）

- 路径：`QStandardPaths::writableLocation(QStandardPaths::AppDataLocation)` 下建 `library.db`，没有目录就先 `mkpath`（`:18-27`）。这是 Qt 标准的应用数据目录，Windows 下通常在 `%APPDATA%/<组织>/<应用>`。
- 连接：用命名连接 `local_library` 避免和别的数据库连接冲突（`:21-25`）；重复 `open()` 时复用已有连接。
- 建表：`CREATE TABLE IF NOT EXISTS local_video`，字段如下（`:36-43`）：

| 字段 | 类型 | 含义 |
| :--- | :--- | :--- |
| `path` | TEXT PRIMARY KEY | 文件绝对路径，天然去重 |
| `title` | TEXT NOT NULL | 文件名（去掉扩展名） |
| `duration` | INTEGER | 时长（秒），探测失败记 0 |
| `size` | INTEGER | 文件字节数 |
| `mtime` | INTEGER | 最后修改时间（Unix 秒） |
| `progress` | INTEGER | 观看进度（秒），断点续播用 |

#### 二、CRUD 与两个刻意的实现选择

对外方法：`list()`（按 `mtime DESC` 排）、`contains()`、`upsert()`、`upsertProgress()`、`progressOf()`、`remove()`（`:49-152`），全部走 `prepare + addBindValue` 参数化，和 MySQL 侧同样的安全习惯。

两个值得说的实现细节：

- **`upsert()` 不用 `ON CONFLICT DO UPDATE`**（`:81-123`）：注释写明 Qt 5.12 自带的 SQLite 版本偏老，UPSERT 语法可能不认。改为先 `contains()` 判断，存在就 `UPDATE`、否则 `INSERT`。注意 `upsert()` 返回值表示**"是否新增"**（insert 返回 true、update 返回 false），不是"是否成功"——失败一律返回 false，调用方需自行区分。
- **`upsertProgress()` 只前进不回退**（`:125-134`）：`UPDATE ... SET progress = MAX(progress, ?) WHERE path = ?`，和服务端观看进度同样的规则；`qMax(0, seconds)` 挡负数。

#### 三、目录扫描在子线程（`scanthread.cpp`）

`ScanThread : QThread` 负责批量扫目录入库。之所以开线程（`scanthread.h:9-13`）：时长要用 `avformat` 打开文件，几百个视频会卡住界面。

- `run()`（`:64-98`）用 `QDirIterator` 递归遍历子目录，按扩展名过滤，`kMaxFiles` 限制单次上限；
- 每个文件 `probeDurationPublic()`（`:28-40`）：`avformat_open_input()` → `avformat_find_stream_info()` → `ctx->duration / AV_TIME_BASE`。**Windows 下非 ASCII 路径传 UTF-8 给 FFmpeg 4.2 可能失败，失败就记 0，不影响入库**；
- 每发现一个发 `found(LocalVideo)` 信号，主线程收到后先 `contains()` 去重（**不重扫已入库的**），再 `upsert()` 并刷新表格（`videomenu.cpp:1636-1642`）；
- `qRegisterMetaType<LocalVideo>()`（`videomenu.cpp:180`）是跨线程信号传递自定义类型必需的；
- `requestStop()` 用原子标志 `m_abort.storeRelease(1)`（`:59-62`），注释写明退出时不能把"仍在运行"的 QThread 交给析构。

#### 四、进度闭环：双击播放 → 关闭回写

本地库和播放器通过进度字段闭环（`videomenu.cpp:207-221`）：

1. 双击表格条目 → `m_library->progressOf(path)` 取进度 → `dialog->playMedia(path, title, progress)`；
2. 关闭播放窗口 → `Dialog::SIG_closed(seconds)` → `upsertProgress(path, seconds)` → 刷新表格；
3. 再次打开时 `MAX(progress, ?)` 保证进度只增不减。

这和服务端"观看进度上报"是两套独立机制：本地库只对**本机文件**生效，服务端进度只对**云端视频**生效，别混为一谈。

### 密码学

项目的密码学集中在 `MediaServer/service/crypto.cpp` 的四个函数 + 客户端 `netclient.cpp` 的 `authKeyOf()`，是一套"**客户端先摘要、服务端慢哈希加盐、比较用定长**"的口令方案。

#### 一、两层口令派生：为什么不是一层

**哈希不是加密**：加密可逆、有密钥；哈希单向、无密钥。口令存储只能用哈希——永远不需要从摘要还原原密码，登录时只需"用同样步骤再算一遍，看是否相等"。

两端的目的完全不同：

- **第一层（客户端 SHA-256）**：让明文密码不上网。`authKeyOf()`（`netclient.cpp:126-131`）把 `phone + ":" + password` 做 SHA-256，注册和登录都只发这个 64 位 hex（`:187,196`），明文只在内存里出现一次。
- **第二层（服务端 PBKDF2）**：让数据库被拖走也难还原。如果只存 `SHA256(phone:password)`，攻击者可用 GPU 每秒几十亿次地撞——SHA-256 是故意快的通用哈希。PBKDF2 把过程拖慢 10000 倍（`crypto.cpp:24-33`：HMAC-SHA256、10000 次迭代、输出 32 字节），离线爆破成本随之上涨一万倍。落库字段为 `pwd_hash CHAR(64)`、`pwd_salt CHAR(32)`（`schema.sql:12-13`）。

盐（`crypto.cpp:10-17` 的 `randomHex(16)`）解决另一个问题：**相同密码不能产生相同摘要**。没有盐的话，库里所有 `123456` 的 hash 一模一样，一次计算命中全部，还能拿彩虹表反查。每用户一份随机盐，彩虹表直接失效。

三步记成一句话：**客户端防"上网被看到"，盐防"批量撞库"，PBKDF2 防"离线暴力"**。

#### 二、定长比较：防时序攻击

`safeEquals()`（`crypto.cpp:36-48`）不是多余的轮子：

```cpp
if (lhs.size() != rhs.size()) return false;  // 长度不是秘密，可以先比
quint8 diff = 0;
for (int i = 0; i < a.size(); ++i)
    diff |= quint8(a.at(i) ^ b.at(i));       // 逐字节异或累积，不提前返回
return diff == 0;
```

普通 `==` / `strcmp` 遇到第一个不同字节就返回，攻击者通过精确测量响应耗时能**逐字节猜出**正确 token——猜对第 1 个字符时响应慢零点几微秒，再猜第 2 个。定长比较保证不管错在第几位，耗时都一样。项目在两个敏感点用了它：登录口令比对（`authhandler.cpp:223`）和推流 token 比对（`authhttp.cpp:146`）。

#### 三、随机数：所有凭据的源头

所有"不可猜测"的东西都来自 `randomHex()`（`crypto.cpp:10-17`），底层是 `QRandomGenerator::global()->bounded(256)`，而不是老的 `qrand()`——后者是线性同余伪随机、种子可推导，`QRandomGenerator` 在 Qt 5.10+ 走系统熵源（Linux 上是 `/dev/urandom`），密码学安全。

| 凭据 | 生成 | 长度 | 用途 | 有效期 |
| :--- | :--- | :--- | :--- | :--- |
| 口令盐 | `randomHex(16)` | 16 字节 → 32 hex | PBKDF2 输入 | 永久（存库） |
| 推流流名 | `randomHex(8)` | 8 字节 → 16 hex | `u<uid>_<hex>` | 10 分钟 |
| pushToken | `randomHex(16)` | 16 字节 → 32 hex | 推流鉴权 | 10 分钟 + 用后作废 |
| 登录 token / uploadId | `QUuid::createUuid()` | 36 字符 UUID | 会话 / 上传任务 | 7 天 / 24 小时 |

UUID 那条线特意手动去括号（`authhandler.cpp:230-233`）而不调 `QUuid::WithoutBraces`，注释写明是为了兼容 Qt 5.11 以下。

#### 四、挡住了什么、没挡住什么

**挡住的（拖库场景）**：库泄露后攻击者拿到 `pwd_hash + pwd_salt`，每个用户都要单独跑 10000 次 PBKDF2 才能试一个候选密码。明文密码从未落库，也从未上网。

**没挡住的三个缺口**：

1. **authKey 是密码等价物**。它虽然单向，但服务端验证的就是它的 PBKDF2 值——抓包拿到 `authKey` 后不需要知道原密码，直接拿它登录即可，哈希的"不可逆"在这里帮不上忙。根因是 TCP 9000 明文（`code-review.md` 中-1），必须上 TLS 或换成质询-响应（challenge-response）协议。
2. **10000 次迭代偏低**。这是较早的推荐值，现在 GPU 集群下已不够看。但它是 `crypto.cpp:23` 的默认参数、两端必须一致——**改迭代次数等于改协议**，老用户存库的 hash 全部失效，要么强制改密，要么在库里加 `iterations` 字段做平滑升级。
3. **数据库口令明文在 config.ini**（`code-review.md` 信息-1），文件已在 `.gitignore` 中不入库，但生产环境应改环境变量注入。

#### 五、和现代方案的差距（面试延伸）

- **PBKDF2 → bcrypt / scrypt / Argon2**：PBKDF2 抗 GPU 能力最弱（内存占用极小，GPU 可海量并行）；bcrypt 和 Argon2 故意吃内存，显卡攻击成本陡增。Qt 5 没内置这些，选 PBKDF2 是"零依赖"的合理取舍。
- **客户端 SHA-256 那层其实是"假安全"**：它防的是明文出现在网络包里，但没有 TLS 时 authKey 被抓到就等于密码泄露。规范做法是 TLS 上传明文密码 + 服务端 Argon2，或用 PAKE（如 SRP）做到双方都不传输密码等价物。
- **盐和 token 没有版本字段**：盐 16 字节写死在 `pwd_salt CHAR(32)`，将来升级到 32 字节盐或更高迭代次数需要改表结构。生产设计会存 `algorithm` + `iterations` + `salt` 三元组，支持渐进迁移。

### OpenGL 显示

`MyOpenGLWidget` 是播放预览、直播预览、独立摄像头窗口共用的显示控件（工程中实际编译的是 `VideoPro/opengl/myopenglwidget.cpp`，`VideoPro.pro:76-77` 包含 `opengl/opengl.pri` 并加入头文件路径）。它继承 `QOpenGLWidget` + `QOpenGLFunctions`，把 `QImage` 作为**纹理**贴到一个四边形上显示——相比 QLabel 贴图，纹理由 GPU 缩放和合成，更省 CPU 且能无损缩放。

#### 一、三个回调 + 一个入口（`myopenglwidget.cpp`）

- **`initializeGL()`**（`:5-19`）：`initializeOpenGLFunctions()` → 黑色背景 → `glEnable(GL_TEXTURE_2D)` → `glGenTextures/glBindTexture` 建一个纹理 → `GL_LINEAR` 过滤。
- **`paintGL()`**（`:23-66`）：清屏 → 绑定纹理 → `glTexImage2D()` 上传 `m_image.bits()` → `getImageScaledSize()` 等比缩放后换算成 NDC 坐标 → `glBegin(GL_QUADS)` 画一个四边形，四个顶点各配 `glTexCoord2f()` 纹理坐标。
- **`resizeGL()`**（`:69-78`）：只做 `glViewport(0, 0, w, h)`。
- **`slot_setImage(QImage)`**（`:82-104`）：外部唯一的送帧入口，存图后 `update()` 触发重绘。

顶点坐标计算（`:41-49`）：把缩放后的图像尺寸除以窗口宽高得到比例，做到等比居中；纹理坐标 `(0,1)→(1,1)→(1,0)→(0,0)` 对应四边形的左下→右下→右上→左上，注意 y 是翻转的（纹理原点在左下）。

#### 二、上传到纹理的格式约定（一个实际修过的崩溃）

`paintGL()` 上传时写死了 `GL_BGRA`（`:35`），因此 `slot_setImage()` 必须先把图像统一成 32 位格式（`:87-99`）：

```cpp
case QImage::Format_RGB32:
case QImage::Format_ARGB32:
case QImage::Format_ARGB32_Premultiplied:
    break;
default:
    img = img.convertToFormat(QImage::Format_RGB32);
```

注释记录了这个坑：若直接传 `Format_RGB888`（3 字节/像素），`glTexImage2D` 按 4 字节/像素读取，会越过缓冲区末尾约 1/3 长度导致**段错误**——这正是早先"打开摄像头后立刻崩溃"的原因。配合 `glPixelStorei(GL_UNPACK_ALIGNMENT, 4)`（`:33`）保证行首对齐。

`QImage::Format_RGB32` 的内存布局正好是 `0xAARRGGBB` 小端序，按 BGRA 读出来顺序正确，所以 Qt 的 RGB32 能直接当 GL_BGRA 用。

#### 三、缩放策略

`getImageScaledSize()`（`:107-111`）用 `Qt::KeepAspectRatio` 等比缩放、不裁剪，窗口拉伸时画面不变形。这和采集端 `fitToFrame()` 的 `KeepAspectRatioByExpanding` + 居中裁剪是有意不同的：**采集端要铺满 1280×720 供编码不留黑边，显示端要完整显示不丢画面**。

#### 四、三处接入点（同一个控件）

| 场景 | 信号源 | 调用链 |
| :--- | :--- | :--- |
| 点播/直播播放 | `VideoPlayer::SIG_getOneImage` | `Dialog::slot_setImage` → `ui->wdg_show->slot_setImage`（`dialog.cpp:28,215-219`） |
| 摄像头独立窗口 | `PicInPic_Read::SIG_sendPicInPic` | `CameraWindow::slot_setImage` → `ui->wdg_camera->slot_setImage`（`camerawindow.cpp:51-54`） |
| 推流预览 | `PicInPic_Read::SIG_sendVideoFrame` | `LiveWindow::slot_videoFrame` → `ui->wdg_video->slot_setImage`（`livewindow.cpp:225-227`） |

三处都复用同一个控件，格式统一和缩放逻辑只维护一份。视频解码线程发来的 `QImage` 已在发送侧 `.copy()` 深拷贝，跨线程传递后由 UI 线程安全使用。

#### 五、版本提醒

这里用的是**固定管线**（`glBegin/glEnd`、`GL_QUADS`、`GL_TEXTURE_2D`），在 OpenGL 3.3+ core profile 下已废弃，但 Qt 的兼容 profile 仍可用。现代写法是 VBO + 着色器 + `glDrawArrays`，原理（纹理上传 + 四边形贴图）不变。
