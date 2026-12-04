# VideoPro音视频项目

## 核心知识点

### 	TCP沾包，半包：

通用解法有四类：定长包、分隔符、长度前缀（TLV）、以及 HTTP 的 `Content-Length`（本质也是长度前缀）。VideoPro 用的是**长度前缀 + 增量缓冲**：先读固定 6 字节头，从里面拿到长度，凑够一整帧再吐给业务层 `FrameDecoder::feed()`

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

​			

### 	二进制协议设计：

`为什么不用 JSON-over-HTTP?`

​	分片上传是硬约束,HTTP需要进行维护，每次需要进行校验，http协议就必须用https使用tls进行加密，否则局域网中无差别，使用自定义协议更方便维护



### FFmpeg解封装/解码:

**解封装（demux）处理的是"容器"，解码（decode）处理的是"编码"**

MP4/HLS 是容器，里面的 H.264/AAC 才是编码格式。解封装只负责从容器里把压缩数据按流取出来，解码才把压缩数据还原成能显示的像素和能播放的采样。

| 结构体                      | 属于哪层   | 装的是什么                                               |
| :-------------------------- | :--------- | :------------------------------------------------------- |
| `AVFormatContext`           | 解封装     | 容器上下文、流数组、`duration`、文件名、中断回调         |
| `AVStream`                  | 解封装     | 单条流的 `index`、`codec_type`、`time_base`              |
| `AVCodecContext`            | 解码       | 解码器状态：`width/height/pix_fmt/sample_rate/channels`  |
| `AVPacket`                  | 解封装输出 | **压缩**数据 + `stream_index/pts/dts`，可能对应 0/1/N 帧 |
| `AVFrame`                   | 解码输出   | **原始**数据 `data[]/linesize[]` + `pts`                 |
| `SwsContext` / `SwrContext` | 后处理     | YUV→RGB32、任意采样格式→S16                              |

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

`getCurrentTime()` 直接返回 `audio_clock`——进度条显示的就是音频时钟。

#### 4. seek 为什么这么绕

`seek()` 只置 `seek_pos/seek_req`；中断回调立刻打断阻塞中的 `av_read_frame()`；`av_rescale_q()` 把微秒换成流的 time_base，`AVSEEK_FLAG_BACKWARD` 落到目标前的关键帧；然后清两个队列、往队列塞 `FLUSH` 包触发 `avcodec_flush_buffers()`，并把 `audio_clock` 和 `video_clock` **一起**对齐到 `seek_pos`。少清一个时钟，后跳时视频就要干等音频追上来。最后再用 `seek_flag_video` 丢掉关键帧到目标时间之间的帧。

#### 5. 收尾顺序

`quit=1` → 中断回调打断阻塞 IO → 清队列 → 等视频线程结束 → `avcodec_close()` → `avformat_close_input()` → `readThreadFinished=true`。`stop(true)` 用 `while (!readThreadFinished) SDL_Delay(10)` 忙等，属于已知技术债。



### 音视频同步问题：

音视频同步的本质是：**两条独立的解码链路，必须对齐到同一个时间轴**。可选方案有三种——以音频为主时钟、以视频为主时钟、以外部系统时钟为主时钟。VideoPro 选的是最经典的**音频主时钟**：声卡按采样率匀速消费，节奏最稳；视频帧则通过"等"来追音频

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

视频超前就 5ms 一轮地等；音频队列为空（纯视频或音频尚未到达）直接跳过等待。注意**只等不丢帧**：视频落后于音频时会立刻显示，不做丢弃或追帧，长时间解码不过来会持续落后。同步精度就是 5ms 轮询粒度。

#### 5. seek 时的同步复位（`videoplayer.cpp:501-555`）

1. `seek()` 只置 `seek_pos/seek_req`，`interrupt_callback` 立刻打断阻塞中的 `av_read_frame()`；
2. `av_seek_frame(..., AVSEEK_FLAG_BACKWARD)` 落到目标前的关键帧；
3. 清空两个 `PacketQueue`，各塞一个 `FLUSH` 假包；
4. **两个时钟一起对齐**：`audio_clock = seek_pos`、`video_clock = 0`、`seek_time = seek_pos`、`seek_flag_audio/video = 1`；
5. 视频线程遇到 `FLUSH` 调 `avcodec_flush_buffers()` 并再次清零 `video_clock`，解码后丢弃 `video_pts < seek_time` 的帧；音频线程遇到 `FLUSH` 清解码器，若 `audio_clock < seek_time` 也跳过。

只清 `video_clock` 而不动 `audio_clock`，后跳时视频帧会卡在"等音频追上来"的循环里几秒——的三个根因之一。另外队列满的节流分支必须让 `seek_req` 放行，否则跳转标志永远进不来。

#### 6. 暂停与进度条的耦合

- 暂停时 `video_thread` 每 10ms 轮询、`audio_callback` 直接把 `stream` 清零返回静音，两个时钟都不推进，恢复后自然对齐。
- `Dialog::slot_TimerTimeOut()` 每 500ms 读 `audio_clock` 回写进度条；`setValue()` 自己也会发 `valueChanged`，曾导致每 500ms 误触发一次 seek。现在用 `m_syncingProgress` 标志区分"程序回写"和"用户拖动"（`dialog.cpp:300-335`）。
- 续播要等 `SIG_TotalTime` 拿到 `duration` 后才有意义，`m_pendingSeek` 在 `slot_getTotalTime()` 里落地，并限幅到 `总时长-2` 秒（`dialog.cpp:288-296`）。

### 生产者消费者



### HLS原理

**HLS = 关键帧对齐的短切片 + 文本清单索引 + 普通 HTTP 分发 + 客户端滚动拉取**，用文件系统的简单性换掉了实时协议的复杂性

HLS的本质一句话就能概括：**把一条视频流切成一堆几秒钟的小文件，再写一个文本清单把它们按顺序串起来，用普通 HTTP 服务器发出去**。客户端不需要专用协议，只要会下载文件、会解码就行。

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

直播的 m3u8 不是完整清单，而是一个**不断滚动的时间窗口**： nginx-rtmp 每切出一片（项目里 `hls_fragment 3`），就把新片追加进列表、把超过 `hls_playlist_length 30` 的旧片删掉。客户端每隔一个分片时长重新 GET 一次 m3u8，发现序号变了就下载新片。

![image-20261203201819284](C:\Users\Lenovo\AppData\Roaming\Typora\typora-user-images\image-20261203201819284.png)

#### 四个绕不开的底层机制

**1. 分片必须从关键帧开始。** TS 分片能独立解码的前提是"每片第一帧是 IDR 关键帧"，否则丢掉前面的参考帧就解不出画面。这就是 `transcoder.cpp:109-124` 两套参数的由来：

| 模式    | 命令                                                         | 切片粒度                          | 代价                             |
| :------ | :----------------------------------------------------------- | :-------------------------------- | :------------------------------- |
| 默认    | `-c copy`                                                    | 只能切在源视频关键帧，实测 5–8 秒 | 零 CPU，但 seek 只能落到这些点上 |
| precise | `-c:v libx264 -g 48 -force_key_frames expr:gte(t,n_forced*2)` | 强制每 2 秒一个关键帧             | 重编码，慢，但 seek 精确到 2 秒  |

`-hls_time 6`（默认）只是"期望片长"，FFmpeg 实际只会**在下一个关键帧**切片，所以时长必然不均——这正是分析文档 9.x 把它列为知识点原因。`-hls_list_size 0` 表示点播保留全部分片（不滚动），列表末尾带 `#EXT-X-ENDLIST`。

**2. 为什么用 TS 而不是 MP4 分片。** MPEG-TS 是"自同步"容器：188 字节定长包、同步字节 `0x47`、每片自带 PAT/PMT。客户端下载任意一片都能独立解封装，不依赖前一片的索引。MP4 的 `moov` box 在文件头，直接拼接会有索引冲突——新版 HLS 的 fMP4 方案解决了这个问题，但本项目用的是经典 TS。

**3. 客户端侧 FFmpeg 做了什么。** `avformat_open_input()` 传入 m3u8 路径时，FFmpeg 的 `hls` demuxer 自动接管：拉 master → 选子列表 → 逐片 HTTP GET → 把多个 TS **虚拟成一个连续流**，上层的 `av_read_frame()` 完全感知不到分片边界。所以前面讲的读线程、PacketQueue、音视频同步那套代码一行都不用改。代价是网络异常会漏到解封装层，这就是 `videoplayer.cpp:565-580` 那段"假 EOF"处理的来源：HLS 在分片衔接、seek 后、网络抖动时会连续返回 `< 0`，代码用 `DelayCount >= 40`（约 2 秒退避）才判结束，而不是看到一次错误就当播完。

**4. 直播和点播在项目里是两条独立链路。** 点播由 `Transcoder` 起 ffmpeg CLI 预切好，存 `/var/media/hls/<分类>/<vid>/`，客户端拿 `hls_url` 直接播；直播由 nginx-rtmp 边收 RTMP 推流边切，存 `/var/media/livehls/`，走 `/live-hls/` 独立 location 并强制 `Cache-Control: no-cache`（nginx.conf:57-60），避免 CDN 缓存住滚动列表。两者目录刻意分开，防止清理逻辑误删。

### 分片上传与断点重传



### nginx-rtmp 拉流/推流

推流是主播用 RTMP 把音视频送进 nginx（1935）；拉流是观众用 HTTP 从 nginx 取 HLS 切片（80）。

![image-20261204200711114](C:\Users\Lenovo\AppData\Roaming\Typora\typora-user-images\image-20261204200711114.png)

#### 一、推流端：采集 → 编码 → FLV 封装 → RTMP

主播端在 LiveWindow 里开摄像头/桌面采集（PicInPic_Read）和麦克风 PCM（Audio_Read），由 SaveVideoFileThread 完成编码和推流。有几个关键点：

推流地址格式是固定的：rtmp://<host>:1935/live/u<uid>_videopro-live-2026。syncLiveUrlWithAccount()（videomenu.cpp:2101-2119）按当前登录 uid 生成这个 URL，并且只覆盖"自动生成的"地址，用户手填的保留。流名 u<uid>_videopro-live-2026 不是随意拼的——末段是鉴权密钥。

网络目标强制用 FLV 封装（savevideofilethread.cpp:352-361）：

```cpp
const bool isNetworkTarget = lower.startsWith("rtmp://") || ...;
if (isNetworkTarget)
    avformat_alloc_output_context2(&m_oc, nullptr, "flv", target.constData());
```

因为 RTMP 协议承载的就是 FLV tag（音视频数据被切成 FLV 的 Video/Audio Tag 传输），所以封装格式必须选 flv。本地录像则按文件后缀自动推断（通常是 MP4）。

写帧用 av_interleaved_write_frame()（:750），而不是 av_write_frame()——前者会按 DTS 排序，保证音视频交错正确。还有个时间基的坑（:744-747）：avformat_write_header() 会把 FLV 的 st->time_base 改成 1/1000，所以算"下一帧目标时间"必须用 av_rescale_q(next_pts, codec time_base, {1,1000})，直接用 st->time_base 会算错。

#### 二、推流鉴权：nginx 回调本机 8081

这段话是在解释一个**直播推流鉴权**的设计：nginx 作为 RTMP 流媒体服务器负责收流，但“要不要允许这条流进来”交给本机 8081 端口的 MediaServer（业务应用）来判断。下面逐层拆解。

1. ##### nginx 配置的两行回调

```nginx
on_publish      http://127.0.0.1:8081/publish;
on_publish_done http://127.0.0.1:8081/unpublish;
```

这是 nginx-rtmp-module 的指令：

- **`on_publish`**：当有主播向 nginx 发起推流（publish）时触发。nginx 会**先挂起、不立即收流**，同步向这个 URL 发一个 HTTP POST 请求。
  - 如果对方返回 **2xx**，nginx 才真正开始接收这条流；
  - 如果返回非 2xx（如 403）或超时，nginx 直接拒绝推流。
- **`on_publish_done`**：推流结束（主播断开）时触发，通知业务层“这条流下线了”。

所以本质是：**nginx 在收流前先问一句“这个主播合法吗？”，合法才收。**

2. **“这个回调由 MediaServer 的 AuthHttp 处理”**

MediaServer 是自己写的应用（C++/Qt 风格，从 `QHostAddress` 看是 Qt 的 QTcpServer），里面有个手写的最简 HTTP 服务 `AuthHttp`，专门监听 8081 接 nginx 的回调。

3. **`AuthHttp::handleSocket()` 的四个细节**

**(a) 只绑回环地址（authhttp.cpp:36）**

```cpp
listen(QHostAddress::LocalHost, port);
```
只监听 `127.0.0.1:8081`，不监听 `0.0.0.0`。这意味着**只有本机进程（也就是 nginx）能访问这个鉴权接口**，外网/局域网都连不进来。这是关键防线——防止别人绕过 nginx 直接伪造一个“鉴权通过”的回调，或者直接调用鉴权接口。

**(b) 用流名最后一段当密钥（:110-112）**
```cpp
// 取 name 中最后一个 '_' 之后的部分，和配置里的 publishKey 比对
```
比如推流地址是 `rtmp://server/live/room123_mySecretKey`，那么 `name = "room123_mySecretKey"`，取最后一个 `_` 后面的 `mySecretKey` 去和配置的 `live/publishKey` 比对。成功才：
- 调用 `publishStarted(name)` 登记这个房间/流；
- 返回 HTTP 200。

这相当于**用推流 URL 里带的口令做鉴权**，简单但有效。

**(c) 手动解析 HTTP**
因为不想引入 HTTP 库，就手写解析：
- 一直收数据，直到遇到 `\r\n\r\n`（header 结束标志）；
- 按 `Content-Length` 继续收 body 直到收全；
- 从 URL query（GET 风格）或 form body（`application/x-www-form-urlencoded`）里取 `name` 参数。nginx 默认用 POST 发回调，但代码两种都兼容，所以“写 POST 是为了兼容两种方式”。
- 设 **5 秒超时**，超时没收到完整请求就断开，防止半开连接（连上但不发数据的连接）堆积把服务拖垮。

**(d) `on_publish_done` 的节流**
推流断开时 nginx 回调 `/unpublish`，AuthHttp 调用 `publishStopped(name)`，把房间从 `LiveRegistry`（在线直播登记表）里移除。这样业务层能实时知道谁在播、谁下播了。

4. 最后那句总结的意思

> “把鉴权外包给本机应用”的模式很常见：nginx 负责高性能转发，业务判断交给熟悉数据库的应用层，用 HTTP 状态码做简单协议。

意思是：

- **nginx 的强项**是高性能的 RTMP 收流/转发，但它不擅长（也不该）直接查数据库、做复杂业务逻辑；
- **业务应用（MediaServer）** 熟悉自己的数据库、用户体系、密钥，由它来做“允不允许推流”的判断；
- 两者之间用**最简单的 HTTP 协议 + 状态码**通信：200 = 放行，非 200 = 拒绝。

这是一种很经典的**分工架构**：流媒体服务器管“流量”，应用服务器管“逻辑”，中间用轻量 HTTP 回调粘合。类似的还有 nginx 的 `auth_request` 模块做 HTTP 鉴权、各种 CDN 的回源鉴权回调等。

---

简单说：**主播推流 → nginx 先问本机 8081“这人合法吗” → 8081 比对 URL 里的密钥，合法回 200 → nginx 才收流；下播时再回调通知。** 这段设计巧在只用回环绑定 + URL 密钥 + HTTP 状态码，就把鉴权做得很轻、很安全。

![image-20261204200816457](C:\Users\Lenovo\AppData\Roaming\Typora\typora-user-images\image-20261204200816457.png)



#### 三、nginx 收到流后：一路进、三路出

application live 的配置（nginx.conf:13-26）让同一条推流同时做三件事：

![image-20261204200944379](C:\Users\Lenovo\AppData\Roaming\Typora\typora-user-images\image-20261204200944379.png)

配置对应关系：

live on：允许一个流被多个观众同时拉（一对多分发）；
hls on + hls_fragment 3 + hls_playlist_length 30：每 3 秒切一片，播放列表保留 30 秒（10 片）滑动窗口，正是前面 HLS 讲的直播模式；
record all + record_unique on：录制成独立文件存 /var/media/live，供回放或归档；
on_publish/on_publish_done：把"有人开播/停播"事件送给应用层。



#### 四、拉流端：观众怎么看到画面

拉流完全不经过 nginx-rtmp 的 RTMP 端口，走的是普通 HTTP：

location /live-hls/ { alias /var/media/livehls/; add_header Cache-Control no-cache; }
hlsUrl 由 videohandler.cpp:430 拼出来：base + "/live-hls/" + name + ".m3u8"，其中 base 来自配置的 media/publicBase——不用 request.host，和项目里分享链接的规则一致。LivePushServer 的 onRoomStarted() 也用同样的规则拼 hlsUrl（livepushserver.cpp:134-135），两处必须保持一致，否则 WS 推给观众的链接和列表里的对不上。

观众拉到 m3u8 后，用的就是前面讲过的同一套 VideoPlayer：avformat_open_input() 里 FFmpeg 的 hls demuxer 自动处理分片下载和拼接，rw_timeout=500000、假 EOF 阈值 40 次、interrupt_callback 那套逻辑对直播同样生效。也就是说点播和直播复用同一个播放器，这是这个项目架构上最省事的地方。

Cache-Control: no-cache 是直播特有的：点播切片可以放心缓存，直播列表每 3 秒变一次，必须让客户端每次重新 GET。

#### 五、房间状态：谁在播、几个人看

这只是"发现直播"的问题，和音视频传输完全解耦：

LiveRegistry（内存表）维护房间：publishStarted/Stopped 由 8081 回调写入，join/leave 维护 viewers 计数（videohandler.cpp:456,484）；
拉列表：C2S_LIVE_LIST 命令从 LiveRegistry::snapshot() 取房间，带 status=live、hlsUrl、viewers 等字段；
主动推送：LivePushServer 在 8082 开 WebSocket（/ws/live），客户端连上立刻收到 snapshot 全量快照，之后收到 live_started / live_stopped / viewers 增量事件（25 秒一次 ping 保活）。这样直播广场不用轮询就能实时更新。
这就是三条通道的完整分工：RTMP 推音视频、HTTP 拉切片、WebSocket 推房间事件。



### OpenCV捕获



### Mysql参数化与事务



### 密码学

