# recordvideo 合并进 VideoPro 的分析与实施方案

**日期：** 2026-11-15
**结论：** recordvideo 的 13 个源文件已全部并入 `VideoPro/live/`，以 VideoPro 为唯一可执行主体；`recordvideo` 工程保留原样作为对照，不再参与构建。

---

## 1. 合并前：recordvideo 的功能模块

| 模块 | 文件 | 职责 | 关键依赖 |
| --- | --- | --- | --- |
| 公共常量与头文件 | `common.h` | FFmpeg/OpenCV 头、`FRAME_RATE=15`、`1280×720`、画中画 `320×240`、音频 44.1kHz/双声道/64kbps、AAC 帧长 1024 | FFmpeg、OpenCV |
| 采集与合成 | `picinpic_read.h/.cpp` | OpenCV `VideoCapture` 抓摄像头、GDI 抓桌面、`fitToFrame` 等比裁切、画中画叠加、RGB→YUV420P | OpenCV core/imgproc/videoio、FFmpeg swscale |
| 音频采集 | `audio_read.h/.cpp` | `QAudioInput` + 20ms 定时器读 PCM(s16) → 凑满 1024 点 → `swr_convert` 转 FLTP | Qt Multimedia、FFmpeg swresample |
| 编码推流 | `savevideofilethread.h/.cpp` | 双队列（视频 YUV / 音频 FLTP）+ `av_compare_ts` 交织 + 稳帧（缺帧重复上一帧）+ h264/aac 编码 + RTMP 输出 | FFmpeg avcodec/avformat |
| 直播控制台 | `livewindow.h/.cpp/.ui` | 设备下拉、三个画面/声音开关、推流地址、开始/结束、状态与时长（显示在窗口标题） | 上述四个模块 |
| 摄像头预览窗 | `camerawindow.h/.cpp/.ui` | 独立顶层窗口，只显示摄像头原始画面 | MyOpenGLWidget |
| 渲染控件 | `opengl/*` | `MyOpenGLWidget`：QImage → OpenGL 纹理 | Qt OpenGL |
| 入口 | `main.cpp` | `QApplication` + 字体 + `LiveWindow.show()` | — |

## 2. 与 VideoPro 的对应关系

| recordvideo | VideoPro 现状 | 处理方式 |
| --- | --- | --- |
| `common.h` | 不存在 | **新增**到 `live/` |
| `picinpic_read.*` | 根目录有旧版（6075B，未在 `.pro` 中引用） | **用新版覆盖**（7842B，含桌面采集与画中画）；旧版移到 `/tmp/videopro_legacy/` |
| `savevideofilethread.*` | 根目录有旧版（12979B，未引用） | **用新版覆盖**（25694B，含双队列与稳帧）；旧版同上 |
| `audio_read.*` | 不存在（VideoPro 只有播放，无采集） | **新增** |
| `livewindow.*` | 不存在 | **新增**，并改造为客户端子模块 |
| `camerawindow.*` | 不存在 | **新增** |
| `opengl/*` | 已有同款 `myopenglwidget` | **不迁移**，复用现有 |
| `main.cpp` | 已有自己的 `main` | **不迁移**，改为 VideoPro 的调试入口 `--live` |
| `resources.qrc` | VideoPro 已有 `resources/resources.qrc` | **不迁移**（record 的 qrc 只引用 `style.qss`，与 VideoPro 无关） |
| `recordvideo.pro` | — | 不合并；依赖项改写到 `VideoPro.pro` |

**冲突点只有一个**：旧版 `picinpic_read` / `savevideofilethread` 与新版同名。因为旧版从未被 `.pro` 引用（是死代码），直接用新版覆盖，不产生行为回退。

## 3. 合并范围

**做：**
- recordvideo 全部运行期功能：桌面采集、摄像头采集、画中画合成、麦克风采集、h264+aac 编码、RTMP 推流、开播状态机、独立摄像头预览窗。
- 主界面两个入口（`pb_goLive`、`pb_sideLiveStudio`）打开直播工作室，按需创建、关闭销毁。
- 设置页的推流地址作为默认地址传入工作室，并持久化。

**不做：**
- 不迁移 `recordvideo` 的 `main.cpp` 与 `resources.qrc`。
- 不重写采集/编码链路（这段已在本计划开始前验证过）。
- 不删除 `recordvideo` 目录（保留作对照与回退，只是不再构建）。
- 不把 `LiveWindow` 改成主界面内嵌页（`QStackedWidget` 里塞一个会抢摄像头的重型控件不合适，独立窗口更符合原交互）。

## 4. 接口调整

| 接口 | 变更 | 原因 |
| --- | --- | --- |
| `LiveWindow::setStreamUrl(QString)` | **新增** | 主界面按设置页地址生成 `rtmp://host:1935/live/<key>` 后传入 |
| `LiveWindow::isLiving()` | **新增** | 主界面/状态栏查询推流态 |
| `LiveWindow::SIG_liveStateChanged(bool, QString)` | **新增信号** | 状态栏 `lb_streamStatus` 显示"推流中 / 已结束" |
| `LiveWindow` 的 `QSettings` | org/app 从 `MediaPro/recordvideo` 改为 `VideoPro/client` | 与主界面共用一份配置，推流地址在设置页可见 |
| `LiveWindow` 析构 | 补 `delete m_cameraWindow` | 原来只在 `closeEvent` 里删，直接 delete 对象会漏掉预览窗 |
| 窗口标题 | `RECORD VIDEO 直播助手 - x` → `VideoPro - 直播工作室 · x` | 统一品牌 |

`PicInPic_Read`、`Audio_Read`、`SaveVideoFileThread`、`CameraWindow` 的接口**一律不动**——它们已经在原工程里验证过，改接口只会引入新风险。

## 5. 依赖调整（`VideoPro.pro`）

```qmake
QT += core gui network sql multimedia        # 新增 multimedia（QAudioInput）
OPENCV_DIR = $$PWD/../res/opencv              # 复用 res/opencv（32 位 MinGW 导入库）
INCLUDEPATH += $$PWD/live $$OPENCV_DIR/include
LIBS += -L$$OPENCV_DIR/lib -lopencv_core420 -lopencv_imgproc420 -lopencv_videoio420
```

部署：`deploy_runtime.ps1` 已支持 `-Dir3`，把 `res/opencv/bin` 也纳入，编译后自动拷 `libopencv_*.dll` 到 exe 同级。

## 6. 实测结果

| 检查项 | 结果 |
| --- | --- |
| `qmake` + `make -j4` | 通过，零错误零链接错误，`debug/VideoPro.exe` 产出 |
| 运行库部署 | `Qt5Multimediad.dll`、`libopencv_core420.dll` 等已在 exe 同级 |
| 主界面回归 | `--shot merge_home.png` 出图，9 页结构未变 |
| 直播工作室 | `--shot-live` 出图，摄像头/音频设备枚举成功，桌面预览正常 |
| 推流 | **未验证**——需要 RTMP 服务端；VM 的 1935 当前不可达 |

## 7. 遗留与风险

1. **推流未端到端验证**：等 VM 的 nginx-rtmp 可达后，用 `rtmp://<VM-IP>:1935/live/videopro` 推一次，再用 `ffprobe` 拉流确认 h264+aac。
2. **三个开关默认勾选**：打开工作室就占用摄像头与麦克风。这是原 recordvideo 的行为，保留；因为窗口是"按需创建、关闭销毁"，不会在客户端启动时常驻占用。
3. **两个工程并存**：`recordvideo/` 目录仍在，修改采集逻辑时容易只改一边。建议在 `recordvideo/README` 或 `VideoPro/live/README` 写明"以 `VideoPro/live/` 为准"。
4. **未使用的旧备份**：`/tmp/videopro_legacy/` 是临时目录，重启即失效；如需长期保留应移到仓库内。
