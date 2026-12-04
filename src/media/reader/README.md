# src/media/reader

> 所属域：**media 视频管线域**（目录重组 S4b 迁入）

## 功能概述

视频/摄像头解码与检测调度层。包含三条链路：

1. **主流水线**（`FFmpegVideoDecoder`）：RTSP/文件 → FFmpeg `h264_rkmpp` 硬解出 NV12 DMA-BUF → RGA 转 RGBA 画框 + RGA 缩放 640x640 送 PpeTask（RKNN NPU YOLO11）推理 → 结果回填后 EGL 渲染上屏；画完框的 RGBA 帧还有一路硬件消费者——`VideoRecorder` 硬编环形缓冲（报警片段）。**非 DRM_PRIME 的 CPU 帧**（本机 CSI 摄像头经 v4l2 直出 NV12 裸流、或纯软解的流）走 sws_scale 转 RGBA 写进同一块 DMA 缓冲，下游画框/推理/渲染共用一套代码——早先版本只认 DRM_PRIME，这类帧会被整帧丢弃，表现为智能识别拍照时"摄像头有流但取不到画面"；
2. **摄像头预览**（`CameraPreviewDecoder`）：v4l2 设备，输入格式按节点能力协商（依次试 MJPEG、NV12、YUYV——USB UVC 给 MJPEG，RK3588 的 CSI 摄像头经 rkisp 只出裸格式）→ MJPEG 走 `mjpeg_rkmpp` 硬解（失败回退 `avcodec` 软解 + sws 转 RGB）、裸格式走 rawvideo 软解 + sws → 同步跑 SCRFD 人脸检测 + 异步跑 PpeTask → CPU 画框 → 帧信号上屏；MJPEG 源同时缓存 JPEG 原始码流供抓拍**零重编码**直存，裸格式源没有码流可存，改为现场编码当前帧；
3. **人脸检测器**（`ScrfdFaceDetector`）：RKNN 版 SCRFD，anchor-free 解码，输出框 + 5 关键点。

## 文件清单

| 文件 | 职责 |
|---|---|
| `ffmpeg_video_decoder.h/.cpp` | 主流水线解码总控：硬解、零拷贝 DMA-BUF 借还、**按通道**级联多模型任务分发、结果合成画框、帧限速（截止期节拍：按流 avg_frame_rate 定间隔，落后重锚丢弃连发）、通道级围栏判定挂钩（禁区/岗区域按形状角色）、报警片段录制挂钩、**帧捕获槽**（供智能识别按需拉最新帧） |
| `video_recorder.h/.cpp` | `VideoRecorder`：画框后的 RGBA → RGA → rkmpp 硬编（hevc/h264）→ Annex-B 环形缓冲区；报警时 dump 裸流/MP4 片段 |
| `camera_preview_decoder.h/.cpp` | 摄像头预览解码：v4l2 输入格式协商（MJPEG/NV12/YUYV）、JPEG 魔数缓存抓拍（裸格式回退现场编码）、SCRFD 同步检测、PpeTask 异步检测、CPU 画框 |
| `scrfd_face_detector.h/.cpp` | SCRFD 人脸检测器（RKNN NPU）：letterbox 预处理、9 输出解码、类别内 NMS |

## 核心类与数据流

```
FFmpegVideoDecoder（QObject，独立 QThread）
  构造参数 InferenceMode 决定是否挂载推理：Cascade=默认，PreviewOnly=只解码+显示+取帧
  （智能识别 QR/OCR），下面第二条分支不存在
  buildCascadeTasks 在 **start()** 里执行（不是构造期）：4 个 PlayerWidget 是 .ui 提升控件、
  构造时拿不到通道号，而 open() 是 setChannel(ch) 紧接 start(url)，只有在 start() 才
  能按 channel_ 解析本通道的槽位。入口的 `if (!tasks_.empty()) return;` 守卫含义是
  "任务集合只在容器为空时建立"，**不是**"改配置必须重启程序"：改模型列表走
  signalStop/waitForStop → releaseTasks()（清空四个并行向量，能删的 PpeTask 真删，
  推理线程未确认退出的转入 quarantine_ 不删）→ 重新 start()，下一次建任务即按新配置
  ModelRegistry::resolveChannelSlots(channel_) → 每槽一个 PpeTask（核掩码进程级轮转，
  不是每通道各自 slotIdx%3）；槽的类别名/运行期参数（报警类 + 生效阈值）留在解码器
  （slotClassNames_/slotParams_）
  av_read_frame → AVPacket(h264) → avcodec(MPP) → AVFrame(DRM_PRIME NV12, fd)
      ├─ fd → RGA: NV12→RGBA（显示缓冲，双缓冲池借出）
      └─ fd → RGA: NV12→缩放 letterbox 640x640 RGB888（image_buffer_t，
                dmaBuffer 借自 dmaBufferPool_）   // 仅 Cascade，每 3 帧一次
                    → tasks_[k]->put(TaskData{time=epoch纳秒, image, resultQueue,
                                              confThreshold, nmsThreshold})
                    → PpeTask 推理 → resultQueue.push(od_results)
  解码线程 tryPop 各任务结果 → 坐标还原/画框进 RGBA
      → 逐槽 AlarmManager::ingest(ch, od, SlotContext) + 收集围栏候选（通道级）
      → 槽循环结束后一次合并围栏判定（禁区/离岗按形状角色裁决）
        → 进入沿匹配（fenceTracks_，IoU 0.3 / 保活 1.5 秒，**匹配前先按角色分池**）
        → 只有"新事件"才 ingestFenceAlarm(role)（throttleSeconds 只作节流下限）
      → emit frameReady(RenderFrame)
  （RenderFrame 携带 dup 出的 fd：所有权移交接收方，接收方负责 close）

CameraPreviewDecoder（QObject，std::thread decodeLoop）
  v4l2 DQBUF → AVPacket(MJPEG 或 NV12/YUYV 裸帧) → 仅 MJPEG 缓存 0xFFD8 起始原始码流（capture() 直存抓拍）
      → 硬解 NV12（vstride 由 planes[1].offset-planes[0].offset / pitch 反推）
      → 软解路径: sws 转 BGR888 / 硬解路径: RGA→CPU memcpy 得 RGBA
      → 每 5 帧: ScrfdFaceDetector::detectRgba（同步，解码线程内）
              + PpeTask::put（异步，结果队列多路复用按 od_results.id 区分）
      → drawDetectionBoxes（CPU 画框进 mmap 像素）→ emit frameReady

ScrfdFaceDetector（final，禁拷贝）
  RGBA → letterbox(左上对齐黑边)→ (px-127.5)/128 float NHWC 640x640
      → rknn_run → 3 层级 [score/bbox/kps]×8/16/32 解码 → 阈值过滤 → NMS
```

### 报警片段录制（VideoRecorder，全程不过 CPU）

```
config.json recording 段 → PlayerWidget::open() 组装 RecorderConfig
  → FFmpegVideoDecoder::setRecordingConfig()（start 前注入，只存参数不分配资源）
decodeLoop 打开流后：用 dec_ctx 的实际宽高 + 流的 avg_frame_rate(退化取 r_frame_rate)
  → std::make_shared<VideoRecorder>(rc) → init(w,h)：
      rkmpp hwdevice + DRM_PRIME/NV12 帧池 + hevc/h264_rkmpp
      + avcodec_parameters 快照（供后台 dump remux 用）
  （init 失败 → reset() + qWarning，只关录制，主流程不受影响）
每帧画完框（RGBA DMA-BUF 已含检测框）：
  videoRecorder_->encodeFrame(dst_buf->fd(), w, h, dst_buf->stride()/4 /*像素口径*/, 墙钟ms)
    → RgaConverter::rgba_to_nv12(src fd → 池帧 NV12 fd)
    → avcodec_send_frame(DRM_PRIME 池帧) → collectPackets() 收 Annex-B 包入环
    → 环满 drop-front（容量 = bufferSeconds × fps）
报警出片段（ClipWriter 后台线程，与 SnapWriter 同一套范式）：
  报警分支 storeAndNotify() 之后 submitAlarmClip(videoRecorder_, ch, cls, ids, 墙钟ms)
    → 路径 data/alarms/yyyyMMdd/ch{N}_{类别}_{HHmmss_zzz}.{h265|h264}（+ 同名 .mp4）
      扩展名跟 recorder->encoderName() 走（退档成 h264_rkmpp 时不会误标 .h265）
    → 任务带 due = 报警时刻 + kClipPostMs(2s)，到点才取窗口：
      "前 3 秒 + 后 2 秒"里的后 2 秒在报警那一刻还没发生
    → dumpAnnexB(上传用裸流) + dumpMp4(网页副本，同批包只加封装不重编)
      ⚠ `dumpMp4` 里帧时间戳要**rescale 到输出流的 time_base**：`avformat_write_header`
        之后 mp4 muxer 会把它改成自己的那一档（本机实测 1/15360）。2026-11-05 之前直接把
        "帧计数"当 muxer 的 tick 写，138 帧（≈5.5 秒）的片段 `ffprobe` 只有 **0.009 秒**
        ——Pad 一帧几十微秒放完，看起来就是"没有视频"。改动后复测口径：
        `ffprobe -show_entries format=duration` 应落在 **5.0~5.6 秒**（fps=25、窗口 3+2 秒，
        环里正好有这个跨度时）；明显小于 4 秒就是时间戳又没换算。
    → AlarmManager::attachVideoClip(ids, 裸流路径, mp4 路径) 回填内存 + AlarmDAO::updateVideoPath
      回填之后 WS 侧只发一条 `alarm_update`（带 clipUrl），不再重发整条 `alarm`（2026-11-05 流程）。
      mp4 没写成时第三参传**空串**（只 qWarning，不发 videoClipSkipped）：裸流已在盘上，本地留档这条不变。
      撤承诺发生在上行那侧——url 档发的就是 mp4，`AlarmUplink::onVideoClipAttached` 拿到空路径
      会替它发一条 `media_failed{reason:"mp4 副本没写成"}`，对端不会静默等一段没有的视频
  队列上限 8，积压时丢最旧（队首窗口的帧早被环覆盖，留着也是残缺）→ 同样发 reportVideoClipSkipped
```

`shared_ptr` 的所有权约定：片段是"报警后 2 秒"才做的延迟任务，ClipJob 自带一份
`shared_ptr<VideoRecorder>`，所以解码线程停止、`FFmpegVideoDecoder` 析构都不会让
后台 dump 摸到已释放的编码器。`VideoRecorder` 因此不再是 QObject（无 parent 语义）。

- 起点自动对齐到窗口内第一个关键帧，故实际时长可能短于 `pre+post`；GOP 默认 1s，误差 ≤1s。
- 每个 IDR 前编码器已内嵌 VPS/SPS/PPS，裸流窗口自足可解码，dump 侧不需要补参数集。
- 池帧借不到时先排空编码器再重试一次，仍失败就丢该帧并计入 `droppedFrameCount()`，绝不阻塞解码线程。

## 使用方法

```cpp
// 主流水线（通道与模型由 config.json 的 video.channels[] 决定，start() 内按通道解析；
// 这一路要开的那条流由 ConfigManager::resolveChannelSource(ch) 解析，见下面那张参数表）
auto* decoder = new FFmpegVideoDecoder(this);
decoder->setChannel(0);          // 必须先于 start()：buildCascadeTasks 用 channel_ 取本通道模型
connect(decoder, &FFmpegVideoDecoder::frameReady, this, &MyView::onFrame);
decoder->start(cfg.resolveChannelSource(0));   // 监控 4 路一律传整条流（含类型/尺寸/循环/超时/重连）
decoder->start("rtsp://192.168.1.10/stream1"); // 只给地址的旧写法仍可用：等价于全部参数取默认
decoder->stop();               // 置 running_=false + interrupt_callback 打断阻塞读帧

// 只取帧、不推理（智能识别 QR/OCR）：构造第二个参数换掉默认模式即可
auto* grab = new FFmpegVideoDecoder(nullptr, FFmpegVideoDecoder::InferenceMode::PreviewOnly);
// PreviewOnly：不 buildCascadeTasks（一个 RKNN 模型都不加载）、不建 64×640×640
// 缓冲池、跳过每 3 帧的 RGA 缩放与分发。frameReady / captureCurrentFramePtr
// 照常工作。画面上因此没有检测框——这是刻意的，二维码/铭牌识别只要原始帧。

// 帧捕获槽：智能识别页（QR/OCR）在自己的线程上"拉最新一帧"，不占队列、不拷贝
const uint8_t* px = decoder->captureCurrentFramePtr();   // RGBA 的 DRM mmap 指针
int w, h, stride;
if (px && decoder->getCurrentFrameInfo(w, h, stride)) {  // 无帧时 ptr=nullptr、返回 false
    // 立刻读完/拷走：只有双缓冲，约 2 帧后这块就被下一帧覆盖
    for (int y = 0; y < h; ++y) memcpy(dst + y * w * 4, px + (size_t)y * stride, (size_t)w * 4);
}
// stride 是**字节**跨度（≠ w*4，RGA 会按对齐放大），QImage 构造要按它逐行拷

// 摄像头预览 + 抓拍
CameraPreviewDecoder preview;
preview.setDetectorConfigs({{.model_path=..., .npu_core_mask=RKNN_NPU_CORE_0, ...}});
preview.start(ConfigManager::instance().smartRecognitionCamera());   // 只走 v4l2 设备节点，1920x1080，输入格式按节点能力协商
preview.capture("/data/capture/snap_001.jpg");   // 直接落盘缓存的 JPEG 原始码流

// SCRFD 人脸检测（须先 init，绑定单线程使用）
ScrfdFaceDetector det;
det.init("/app/models/scrfd_32g.kmodel", RKNN_NPU_CORE_2);
std::vector<ScrfdFaceBox> faces;                 // {cv::Rect rect; float score;}
det.detectRgba(rgbaPixels, width, height, stride /*>=width*4*/,
               faces, 0.5f, 0.4f);               // 返回 false=链路失败而非"没人"
```

### 一条流的参数落到 FFmpeg 的哪里

`start()` 两个重载：`start(VideoSourceCfg)` 是监控 4 路的正口径，`start(QString url)`
只给地址（等价于 `VideoSourceCfg{url}`，其余全默认）。**每个默认值都刻意等于加注册表之前的行为**，
所以老 config（内联地址、没有 `sources` 段）解出来的流开法与改动前逐字一致。

| `video.sources[]` 字段 | 生效位置 | 不指定时（= 旧行为） |
| --- | --- | --- |
| `type` | 判型只看 `camera`：`type` 非空 → `type=="camera"` 才算采集节点；`type` 空 → 按 `url` 前缀 `/dev/video` 嗅探（`isCaptureNode`，`ffmpeg_video_decoder.cpp:694`）。文件与网络流都不声明 `AVInputFormat`，交给 FFmpeg 探容器 | 嗅探 |
| `width`/`height` | 仅采集节点：写进 `video_size` dict。**两边都 >0 才算写了**，半套尺寸当没写 | 回落 `smartRecognition.camera_size` |
| `fps` | 仅采集节点：写进 `framerate` dict | `<=0` → 30 |
| `inputFormat` | 仅采集节点：非空 → 先试这一档，失败仍继续往下；空 → 三档 `nv12`/`yuyv`/`mjpeg` 顺序协商。阶梯**末位恒为空串档**（"什么都不指定"），填错格式不至于彻底打不开。文件与网络流只开一次，不跑阶梯（否则 RTSP 连不上要把超时乘四） | 三档协商 |
| `timeoutMs` | `AVIOInterruptCB` 里的墙上时钟预算，**只夹"打开 + `av_find_stream_info`"这一段**；探测一结束就把回调换回"只看 `running_`"，否则 10 秒没新包的正确摄像头会被判成断流反复重开。**换回调之外还必须把 `openCtx.budgetMs` 清零**：rtsp 解复用器与内层 tcp 上下文在 open 时各拷了一份回调，opaque 仍指向 `openCtx`，只换 `fmt_ctx` 上那份够不着——实测 `timeoutMs=8000` 的 1080p 流每约 7 秒被 `AVERROR_EXIT` 打断、按 `reconnectMs` 重连（40 秒只出 665 帧），清零后 25 秒零断流 | `<=0` = 不设限，只有 `stop()` 能打断 |
| `hardwareDecode` | `true` 才建 `rkmpp` 设备并挂 `get_format=GetHWFormat`；`false` 完全不碰硬解，帧是 CPU 内存里的软解帧（走已有的 `sws_scale` 分支） | `true` |
| `loop` | 仅非采集节点：`av_read_frame` 返回 `AVERROR_EOF` → `av_seek_frame(-1, 0, BACKWARD)` + `avcodec_flush_buffers` 继续放，收场原因记一次 `looped` 日志 | `false` = 播完就停 |
| `reconnectMs` | 只有以 `PassEnd::Failed` 收场才重连：等这个间隔（**100ms 分片睡**，`stop()` 不会被整段睡住）重建上下文再来一遍。`StoppedByUser` 与 `StreamEnded`（loop=false 的文件播完）**都不重连** | `<=0` = 打不开就报错、播完就停 |

RTSP 源一律带 `rtsp_transport=tcp` 打开（判型 `isRtspSource`：`type` 非空看 `type=="rtsp"`，
空则按 `rtsp://` 前缀嗅探），与国标路 `gb28181_media.cpp` 同口径。FFmpeg 默认走 UDP，
本机 wlan 上拉 1080p HEVC 实测丢 RTP 包（`RTP: missed N packets` → `Could not find ref with POC`）
导致花屏，同一路改 TCP 后 10 秒零告警。

### RTSP 低延迟（实时流专项）

TCP 解决了丢包，但**固定节拍循环会把 TCP/FFmpeg 内部积压的包永久留住**——节拍器
按 `frame_count×interval` 主动 sleep，任何一次网络抖动都变成一段只增不减的延迟。
RTSP 路因此做三件事把延迟压住：

1. **解复用低延迟参数**：`fflags=nobuffer` + `max_delay=0` + `reorder_queue_size=0`
   （TCP 已保序，不用重排队列）+ `probesize=32768` + `analyzeduration=500000`（缩短开流探测）。
2. **跳过节拍器**：`pacerEnabled` 对 RTSP 置 false（与 v4l2 同口径），让 `av_read_frame`
   阻塞在网络读上、跟源同速，不再主动攒包。日志里 `pacer=off(live rtsp)` 即此路生效。
3. **陈旧帧跳过**：用帧 PTS 换算采集墙钟，与当前墙钟比；超过 `kMaxLiveLatencyMs=800` 的
   帧只解码不渲染（RGA/推理/绘制/emit 全跳），把耗时留给后续帧排积压。解码器仍按序
   喂帧（参考链不断），丢的只是显示；`[LOWLAT] skipped stale frames` 日志反映积压量。
4. **解码器 `AV_CODEC_FLAG_LOW_DELAY`**：不等待 B 帧重排，解到即出，对所有源无副作用。

效果：端到端延迟稳定 < 800ms（无 `[LOWLAT]` 日志即零积压），界面帧率等于网络真实送达率
（不再是"用积压换来的假 25fps"）。若仍嫌帧率低，根因在网络抖动/带宽，应换子码流或降规格。

`decodeLoop()` 现在只是**外环**（要不要再来一遍），一遍的完整生命周期在 `decodeOnce()` 里；
所有早退出口统一返回 `PassEnd`，所以"这一路是被谁结束的"只在一个地方判定一次。
`emit finished()` 挪到外环，重连成功不会多发一次结束信号。

## 依赖关系

- **上游调用**：`src/ui/mainwindow/*`（UI 窗口持有解码器）、`main.cpp`；
- **下游依赖**：`src/base/buffer`（DmaBufferPool/DmaFrameBuffer）、`src/media`（RgaUtils）、`src/ai/yolo11`+`src/ai/task`（PpeTask/TaskData）、`src/base/queue`（PriorityQueue）、FFmpeg(libav*) + MPP、RKNN runtime（SCRFD）、EGL（fd→纹理渲染）、Qt（信号槽）。

## 注意事项

- **录制只在硬编可用时开启**：`init()` 不回落 CPU 软编——4 路 1080p 的 x264 会把 CPU 吃满、
  直接拖垮检测与显示，"宁可不录也不能为录制牺牲主流程"。因此 `droppedFrameCount()` 持续增长
  或日志出现 `recording disabled` 时，应先看 VPU/RGA 负载而不是改码率。
- **RGBA stride 必须换算成像素再传**：`DmaFrameBuffer::stride()` 是字节 pitch，而 RGA 的
  `wstride/hstride` 单位是像素/行（详见 `src/media/README.md`），RGBA 要 `/4`。
  传错时内核会报 "required ... byte but only got ..."，`VideoRecorder::encodeFrame()`
  入口另有 `wstride` 合理性检查（`<w` 或 `>2w` 直接判为误传并丢帧）。
- **每槽循环不能合并**：`BoxSmoother` 按**单一标签空间**做 IoU 匹配，把多个槽的框合成一份列表会让
  不同模型的同类号互相认错、画框抖动。所以画框与 `ingest` 都保持逐槽进行；只有**围栏**是通道级判定，
  在槽循环结束后用本帧收集的候选跑一次（`dislayImage` 还是带框的本帧缓冲，快照/片段才带得出框）。
- **围栏是"进入沿"事件，不是电平**：`fenceTracks_`（每解码器一份，只被本通道解码线程访问，
  与 `boxSmoother_` 同口径、无需加锁）把同一目标的连续命中归并成一次事件——匹配上只续期不报警，
  匹配不上才算新事件并报警，离开超过 1.5 秒事件结束、再触发算新事件。
  **事件带角色、匹配前先比角色**（`tr.role != v.role` 直接跳过）：不分区的话，一个人的闯入 track
  会把他随后的离岗命中续期掉，离岗永久静默。track 数量按角色翻倍是预期代价，不应无界增长。
  离岗仍以"本帧检到该类别的人"为前提——没人 = 岗位无人，本模块不做。
  `decodeLoop()` 开头与 `boxSmoother_` 一起清空（重开流即新的一段监控）。
- **热更新分三级，改哪级决定代价**：
  - **重开该路**——设置页改 `channels[].models` / `enabled` 后走
    `signalStop → waitForStop → releaseTasks() → start()`，任务集合按新配置重建。
    ⚠ 这条路有代价且今天仍在：`buildCascadeTasks()` 在 `tasks_` 非空时直接早退、`stop()` 不清
    `tasks_`，只有 `releaseTasks()` 会清；而 `start()` 会在保留下来的任务上重跑
    `PpeTask::start()→init()`，每次新建 `YOLO11Model` 与队列且不销毁（`rknn_destroy` 全仓零调用）
    ⇒ **一次重开漏一份 NPU 上下文**。别在验证时反复走这条路。
  - **在线换参数**——改模型参数表里的 `alarm_class` 或 `conf_threshold` 走
    `updateSlotParams()`：只改写 `slotParams_`（`SlotRuntimeParam{报警类别, conf, nms}`），
    解码线程每帧在 `slotParamMtx_` 内拷一份快照，一份快照同时喂 `TaskData`（阈值）与
    `SlotContext`（报警类别），画面不重连、NPU 不重建。
    判据是**形状**：槽位数与配置不符（例如该路走的是默认回退模型）时返回 false，
    调用方据此退回整路重开——**这个 bool 不能做成静默 no-op**，否则每次模型列表改动都会
    变成"老阈值永远留着"。
    ⚠ 它只覆盖**正在跑**的路：已停但没 `releaseTasks()` 的路下次 `start()` 仍按建任务时的
    配置走，所以 GUI 侧的兜底不是"下次开流自然生效"。
  - **换流也走"重开该路"**——每路的「选流」下拉、「浏览」（在注册表里建一条 `type=file` 的流并引用）、
    「清空」，以及「视频流管理…」确定后被改动或被删除影响到的那几路，全部经 `applyChannelConfigNow()`。
    "改了视频源地址只落盘、要重启才换"这一档已经没有了；剩下的只落盘项是**流备注**（不进解码参数）。
  同数量原地换模型仍未接线（`PpeTask::reloadModel()`，详见 `plan/roadmap.md` P1-2）。
- **重开前必须把对象搬回 GUI 线程**：`start()` 里 `moveToThread(thread_)` 之后，本对象的线程归属
  就在解码线程上；那一轮 `QThread` 析构后归属仍挂在那条已不存在的线程上，下一次 `start()` 的
  `moveToThread` 会被 Qt 拒绝（`Current thread ... is not the object's thread`），于是
  `started → decodeLoop` 这条队列连接投递不出去，**本路一帧都不出**（画面静默冻在最后一帧）。
  `start()` 因此额外挂了一个 `finished` 的 DirectConnection：由正在结束的线程自己把对象搬回
  开流线程，并用 `liveLoops_ == 0 && currentThread() == thread()` 两个判据避免抢搬
  （被遗弃的旧循环可能晚于新一轮 `start()` 才退出）。回归位：`tests/test_channel_reload.cpp`。
- **NPU 负载 = Σ各通道模型数**：4 通道 × 3 模型 = 12 路推理任务会打爆 3 个核。任务创建时按进程级
  轮转分配核，总数 > 6 只打软告警、不拦截；跨通道共享一份模型上下文是尚未做的优化。
- **模型输入约定**：PpeTask 收到的是 RGA letterbox 后的 640x640 RGB888 DMA-BUF，坐标还原靠 `letterbox_t{x_pad,y_pad,scale}`；SCRFD 是左上对齐黑边填充，逆变换只除 scale。

- **fd 所有权**：`RenderFrame` 的 fd 为 `dup()` 产物，接收方必须 `close()`；AVFrame DRM fd 归 ffmpeg，禁止关闭；`pHWDeviceCtx` 存在 1 个 buffer 引用泄漏（已登记）。
- **帧捕获槽是"看一眼"，不是帧交付**：`captureCurrentFramePtr()` 返回的是解码线程正在轮流写的双缓冲之一，
  指针本身在解码器运行期间一直有效，但**内容约 2 帧后就被覆盖**，取到必须当场读完；调用方（智能识别页）
  负责"先停自己的取帧线程、再 `decoder->stop()`"，`stop()` 会把指针置 nullptr 作为兜底。
  需要跨线程安全交付帧请走 `frameReady` 信号（自带 dup fd）或 `src/base/queue/latest_frame_slot.h`，别拿这个接口当队列用。
- **线程约束**：ScrfdFaceDetector 的 `rknn_context` 非线程安全，仅在解码线程内使用；`stop()` 后 `tasks_`
  故意不 delete（detach 线程可能仍在回调，防 UAF），只有 `releaseTasks()` 在"解码循环已退出 +
  逐个 `isThreadFinished()` 确认"的前提下才真删，确认不了的转入 `quarantine_`（宁可漏一个对象，
  也不在 detach 的线程脚下抽走内存）；`dmaBufferPool_` 借用遵循"最后一个引用释放自动归还"，新增提前 return 必须保证归还。
- **已知隐患**（详见各文件头注释）：
  - `image_buffer_t::time`/`TaskData::time` 实际为 **epoch 纳秒**，而 `common.hpp` 文档写毫秒、`src/business/alarm` 限流常量按纳秒比较——单位三方不一致，勿随手"换算"；
  - EOF drain 分支仅 unref 尾部 packet，可能丢最后几帧；
  - `camera_preview_decoder` 的 `ppeTasks_` 生命周期策略与主流水线"只停不删"不同，退出时序敏感；
  - EAGAIN 忙等依赖 v4l2 阻塞模式，非规范做法（性能可接受，已注释登记）。
