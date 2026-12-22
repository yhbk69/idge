// video_decoder.h
//
// ============================================================================
// FFmpegVideoDecoder —— 主流水线"解码-推理-画框"驱动器（视频通道侧总控）
// ============================================================================
// 职责：
//   1. 在独立 QThread 中运行 decodeLoop()：FFmpeg(h264_rkmpp) 硬解出
//      NV12 DMA-BUF → RGA 转 RGBA(双缓冲) → 每3帧 RGA 缩放 640x640 分发给
//      级联推理任务(PpeTask) → 从各任务结果队列取框画到 RGBA 上 → emit frameReady。
//   2. 持有并管理级联多模型：每个非空模型路径一个 PpeTask(独占推理线程)
//      + 一个独立结果队列(slotQueues_)，互不干扰、按槽上色。
//   3. 构造参数 InferenceMode=PreviewOnly 时退化为"纯取流器"：只解码 + 转 RGBA +
//      emit frameReady/供 captureCurrentFramePtr 取帧，不加载任何 RKNN 模型、不建
//      推理线程（智能识别 QR/OCR 只要一帧原始画面，不该占用 NPU）。
//
// 线程模型与所有权约定（重要）：
//   - this 被 moveToThread(thread_)，decodeLoop 在该线程执行；
//     running_ 为 atomic<bool>，跨线程读写安全（配合 FFmpeg 中断回调退出）。
//   - frameReady 携带的 RenderFrame.fd 是 dup() 出来的独立 fd，
//     接收方(渲染侧)负责 close()，与本类的双缓冲生命周期解耦。
//   - tasks_ 中的 PpeTask 在析构/stop() 中只请求退出、不 delete（生命周期
//     随进程，属已知的"故意泄漏"，避免 detach 后 delete 触发 use-after-free）。
// ============================================================================
#ifndef VIDEO_DECODER_H
#define VIDEO_DECODER_H

#include <QObject>
#include <QThread>
#include <QString>
#include <atomic>
#include <mutex>
#include <thread>
#include <vector>
#include <string>
#include <memory>

extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext_drm.h>
}

#include "gl_video_widget.h"
#include "priority_queue.h"
#include "DmaBufferPool.h"
#include "easy_timer.h"
#include "yolo11_model.hpp"
#include "common.hpp"
#include "base_task.h"
#include "priority_queue.h"
#include "ppe_task.hpp"
#include "video_recorder.h"
#include "fence_shape.h"
#include "ConfigManager.h"   // VideoSourceCfg：一条流的打开参数（base 在 media 之下，方向合法）
#include "ladder_guard.h"    // 登高守护状态机（纯逻辑，biz 在 media 之下，方向合法）
#include "fire_guard.h"      // 动火监护状态机（明火在场需≥2人，纯逻辑）

/**
 * @brief 一个级联槽位在运行期可换的模型参数
 *
 * 为什么合成一个结构体而不是每样一个 vector：这三样都是"模型的参数"，
 * 都由设置页在解码器跑着的时候改，都必须让解码线程每帧取一份快照才能生效。
 * 分成三个容器就是三条锁、三种可能各自漂移的状态——本仓已有过"两处各读一份配置"
 * 导致显示与行为不符的教训，这里从形状上堵掉。
 *
 * 阈值不在这里做"缺键判定"：回落链已在 ModelRegistry::resolveConfThreshold() 走完，
 * 到这里就是最终值。
 */
struct SlotRuntimeParam
{
    QStringList alarmClasses;      ///< 报警类别列表，空 = 只画框不报警
    float confThreshold = 0.25f;   ///< 生效置信度（与 detect() 形参默认值同数）
    float nmsThreshold = 0.45f;    ///< 生效 NMS 阈值
};

class FFmpegVideoDecoder : public QObject
{
    Q_OBJECT
public:
    /**
     * @brief 是否挂载级联推理任务
     *
     * Cascade     —— 默认，监控流水线用：构造时 buildCascadeTasks() 加载 RKNN 模型。
     * PreviewOnly —— 只取帧显示/抓帧（智能识别 QR、OCR）：不建 PpeTask、不分配
     *                640×640 缓冲池、不做每 3 帧预处理，NPU 完全不参与。
     */
    enum class InferenceMode { Cascade, PreviewOnly };

    explicit FFmpegVideoDecoder(QObject* parent = nullptr,
                                InferenceMode mode = InferenceMode::Cascade);
    ~FFmpegVideoDecoder();

    /**
     * @brief 按老口径只给一个地址开流（CLI -i、测试、内联 source 的通道都走这条）
     *
     * 等价于 start(VideoSourceCfg{url})：类型空着 → 解码循环里按 `/dev/video` 前缀嗅探，
     * 采集尺寸/帧率沿用旧口径（全局 smartRecognition.camera_size + 30fps），
     * 循环/重连/超时全关 —— 与加"视频流注册表"之前的行为逐字一致。
     */
    void start(const QString& url);
    void enableClipTimeline() { clipTimeline_ = true; } // 在启动解码线程前调用
    void pauseClip(bool paused) { clipPaused_.store(paused); }

    /**
     * @brief 按一条解析好的流开流（video.sources[] 引用出来的结果，正式路径）
     *
     * type/inputFormat/width/height/fps 直接进 avformat_open_input 的参数；
     * hardwareDecode=false 就不建 rkmpp 设备（帧落在 CPU 内存，走既有 sws 分支）；
     * loop 只让文件源播完回到开头；reconnectMs>0 时打开失败或断流后按间隔重试。
     */
    void start(const VideoSourceCfg& source);
    void stop();
    // 两阶段停止：先 signalStop 通知所有解码器退出（不阻塞），
    // 再 waitForStop 等待线程实际退出。用于 closeEvent 并行停止多路解码器。
    void signalStop();
    void waitForStop();
    void setChannel(int ch) { channel_ = ch; }

    /**
     * @brief 本路 decodeLoop 是否还在跑（start() 拒绝重启用的同一判据）
     *
     * 热更新流程要靠它确认"旧循环真的退了"：signalStop()+waitForStop() 之后
     * 若仍为 true，说明解码线程被超时遗弃，此时绝不能碰 tasks_，也不能 start()。
     */
    bool isLoopAlive() const { return liveLoops_.load() > 0; }

    /**
     * @brief 丢弃本通道全部推理任务与槽位表，让下一次 start() 按新配置重建
     *
     * 调用前提（两个都必须满足，否则是 UAF）：
     *   1. 已在 GUI 线程 signalStop() + waitForStop()，且 isLoopAlive()==false；
     *   2. 由 GUI 线程调用（解码循环已退出，tasks_ 不再有并发访问者）。
     * 只 delete 推理线程已确认退出(isThreadFinished())的任务；未确认的转入
     * quarantine_ 并打告警——沿用 stop() "只停不删"的既有政策，detach 后的推理线程
     * 仍可能访问对象。正常路径走不到 quarantine_，只有 NPU 卡死才会攒。
     */
    void releaseTasks();

    /**
     * @brief 在线替换各槽位的运行期模型参数（报警类别 + 置信度 + NMS）
     * @param params 下标 = 槽位；长度必须等于当前槽位数
     * @return false 表示槽位数不匹配（模型列表变了），调用方应改走 releaseTasks+重开
     *
     * 这是唯一允许在解码器运行期从 GUI 线程调的接口：只换这几个值，不动任务、
     * 不动队列、不碰 NPU 上下文。报警类别本就在每帧的 SlotContext 里现取，
     * 阈值则随每帧的 TaskData 交给推理线程——同一次快照，同一个锁。
     */
    bool updateSlotParams(const std::vector<SlotRuntimeParam> &params);

    /**
     * @brief 报警片段录制器（硬件编码环形缓冲区）
     * @return: 未启用录制时为空 shared_ptr
     *
     * 返回引用计数副本而非裸指针：报警片段是"报警后若干秒"才执行的延迟任务，
     * 任务持有自己的 shared_ptr，解码线程停止/本对象销毁后编码器依然存活。
     */
    std::shared_ptr<VideoRecorder> videoRecorder() const { return videoRecorder_; }

    /**
     * @brief 读当前捕获帧的几何信息（供智能识别 QR/OCR 使用）
     * @return 宽高都>0 时 true；尚未产出任何帧时 false（此时 stride 不可用）
     *
     * stride 是 dst_buf 的行字节跨度，**不等于** width*4，按它逐行拷才正确。
     */
    bool getCurrentFrameInfo(int &width, int &height, int &stride) const;

    /**
     * @brief 获取当前帧的 CPU 可读指针（供智能识别 QR/OCR 使用）
     * @return 指向 RGBA 像素数据的指针；尚未产出帧时返回 nullptr
     *
     * 指针来自 DmaFrameBuffer 的 DRM mmap，CPU 可直接读，无需再拷贝到堆。
     * 配合 getCurrentFrameInfo() 取宽高与 stride。
     *
     * 两条使用约束（本接口是"看一眼最新帧"，不是帧交付）：
     *   1. 解码器只有双缓冲（dst_bufs[2]），本帧指针在约 2 帧后就会被下一帧覆盖，
     *      拿到后要立刻读完/拷走，不能存起来晚点用。
     *   2. stop() 会把指针置空并随后释放 DmaFrameBuffer；跨线程调用方必须在
     *      stop() 之前停止取帧（智能识别页即按"先停扫描线程、再停解码器"收尾）。
     */
    const uint8_t* captureCurrentFramePtr() const;

    /**
     * @brief 配置报警视频录制（须在 start() 前调用）
     * @param cfg: 录制参数（来自 config.json 的 recording 段）
     *
     * 这里只保存参数：录制器与硬件编码器都要等 decodeLoop 打开流、
     * 拿到真实分辨率和帧率之后才能建立，所以构造动作在 decodeLoop 里。
     * cfg.enabled=false 时整条录制链路不分配任何硬件资源。
     */
    void setRecordingConfig(const RecorderConfig &cfg);

signals:
    void frameReady(RenderFrame frame);
    void clipProgress(qint64 positionMs, qint64 durationMs, qint64 alarmMs);
    void finished();
    void error(QString msg);
    void statusChanged(int channel, int online);

private:
    /**
     * @brief 线程入口：外环只管"要不要按 reconnectMs 再来一次"
     *
     * 拆成两层是因为重连要重复的是整段"打开→建解码器→读帧→释放"，而不只是打开那一步：
     * 内层已经按既有顺序把 fmt_ctx/dec_ctx/DMA 缓冲都收尾了，外层再进一次就是干净的一路流。
     * 退出条件只有两个：running_ 被 stop() 置假，或 source_.reconnectMs<=0（旧行为）。
     */
    void decodeLoop();
    /**
     * @brief 一次完整的"打开→读帧→释放"，返回收场方式供外环判要不要重连
     *
     * StreamEnded（文件放完且没开 loop）与 StoppedByUser（stop() 过）**都不许重连**：
     * 前者重连等于偷偷替用户开了循环播放，后者重连会让"停止"按钮失效。
     * 其余退出（打不开、探测失败、没有视频流、缓冲分配失败）算 Failed，
     * 配了 reconnectMs 就按间隔再来一次。
     */
    enum class PassEnd { StoppedByUser, StreamEnded, Failed };
    PassEnd decodeOnce();
    /**
     * @brief 这一路要不要再来一次：stop() 之后（running_ 假）永远不重连
     *
     * 判据只有这一处：`stop()` 与 `reconnectMs>0`。写成函数是为了让 decodeOnce 里
     * 九个失败出口和正常收尾都走同一条判据，避免出现"某条错误分支忘了重连"。
     */
    bool reconnectWanted() const { return running_.load() && source_.reconnectMs > 0; }
    /**
     * @brief 为本通道构建级联推理任务（首次 start() 时调用，幂等）
     *
     * 槽位来自 ModelRegistry::resolveChannelSlots(channel_)：通道在 config 里
     * 只写模型库 id 列表，路径/标签/报警类别由模型库与参数表解析。
     * 必须在 setChannel() 之后调用，否则 channel_ 还是默认的 0，四路会共用
     * 通道 0 的模型列表。
     */
    void buildCascadeTasks();

    QString url_;
    // 本次要开的流：url_ 是它的地址副本（日志/状态栏都读 url_，不新开一条读法）。
    // type 为空 = 按 url 前缀嗅探（旧口径），所以 start(QString) 那条路进来时
    // 除 url 外全默认，行为与加注册表之前逐字一致。
    VideoSourceCfg source_;
    int channel_ = 0;
    QThread* thread_ = nullptr;
    // 运行标志：true→false 时通过 FFmpeg interrupt_callback 打断阻塞的
    // av_read_frame/avcodec_receive_frame，实现解码线程快速退出；
    // 由 start() 置 true（stop() 不再复位，避免复活超时遗弃的旧循环）
    bool clipTimeline_ = false;
    std::atomic<bool> clipPaused_{false};
    std::atomic<bool> running_{false};
    // ===== 读帧"无包看门狗"（审计 P2-10）=====
    // 实时源连续 kReadStallMs 没有任何成功的 av_read_frame 就打断本次读取，
    // 让外环走 Failed→重连；文件源不设限。参数包常驻成员（栈上回调结构会悬垂，
    // 见 decodeOnce 里 OpenInterrupt 的同款教训）。
public:
    struct ReadInterrupt {
        std::atomic<bool> *running = nullptr;
        std::atomic<qint64> *lastPacketMs = nullptr;  // 最近一次 av_read_frame 成功的墙上毫秒
        std::atomic<bool> *stallTripped = nullptr;    // 触发标记（重连日志要说清原因）
        qint64 stallMs = 0;                           // <=0 = 不设限
    };
private:
    ReadInterrupt readCtx_;
    std::atomic<qint64> lastPacketMs_{0};
    std::atomic<bool> readStallTripped_{false};
    // 存活 decodeLoop 实例计数：++/-- 由 RAII 守卫覆盖所有退出路径。
    // start() 拒绝在 >0 时重启（旧线程还持有本对象状态）；
    // stop() 等待超时后遗弃线程时靠它兜底，QThread 由 finished→deleteLater 回收
    std::atomic<int> liveLoops_{0};
    // 640x640 RGB(BGR888) DMA 缓冲池（借出-归还语义：tryAcquireSharedPtr
    // 返回 shared_ptr，最后一个引用(含 image_buffer_t::sp_dmaBuffer)释放时自动归还）
    std::shared_ptr<DmaBufferPool> dmaBufferPool_;

    // ===== 级联多模型：每个非空模型一个推理任务 + 一个结果队列 =====
    // PreviewOnly 模式下这些容器保持为空，见下方 inferenceEnabled_。
    std::vector<PpeTask*> tasks_;                  // 推理任务(每个一个线程)
    std::vector<std::shared_ptr<PriorityQueue<object_detect_result_list>>> slotQueues_; // 各任务的结果
    // 每槽位独立的类别名表：slotClassNames_[k] 对应 tasks_[k] 模型的标签文件。
    // 级联各模型类别不同（coco80 / helmet 2类 / vest 2类…），共用一张表会把
    // helmet 的 cls_id 套用 coco 类名导致报警类别错标（2026-09-24 修复）。
    std::vector<std::vector<std::string>> slotClassNames_;
    // 与 slotClassNames_ 同下标、同长度的中文显示名（UTF-8），只给画面叠加用。
    // 数据源是与 labels.txt 逐行对齐的 label_zh.txt；没写中文表的模型回落英文。
    // 建任务那刻写定、之后只读，协议/报警字段仍用英文的 slotClassNames_。
    std::vector<std::vector<std::string>> slotClassNamesZh_;
    // 每槽位模型的版本串 `<库id>@<meta.version>`，与 slotClassNames_ 同下标，建任务时一次写定。
    // 报警要打"这条是哪版模型检出的"（v1 §13.2.1 的 modelVersion），而库可以在运行期被
    // 重新导入/换文件——所以这里存的是**加载那刻**解析出的版本，报警落地后就再也不动，
    // 否则历史报警显示的会是"今天这一版"。取不到库 id 或 meta 时是空串（详情框显示"未知"）。
    std::vector<QString> slotModelVersions_;
    // 每槽位模型的运行期参数（报警类别 + 生效阈值），与 slotClassNames_ 同下标。
    // 报警类别随结果一起传进 AlarmManager::ingest 的 SlotContext，阈值随 TaskData
    // 传进 PpeTask——两者都走"每帧一份快照"这一条路，所以共用一个容器而不是两个：
    // 分开就是两条锁、两种漂移可能。按通道配置后也不再写任何全局单例的槽表。
    // **唯一允许运行期改写的槽位容器**：写方是 GUI 线程的 updateSlotParams()，
    // 读方是解码线程每帧一次的快照拷贝，故由 slotParamMtx_ 保护（只锁这一次拷贝，
    // 与模型加载/NPU 调用完全不重叠）。其余向量运行期只读。
    std::vector<SlotRuntimeParam> slotParams_;
    std::mutex slotParamMtx_;              ///< 只保护 slotParams_ 的读写

    // releaseTasks() 里"推理线程未确认退出所以不敢 delete"的任务转入这里（见其注释）。
    // 只在 NPU 卡死导致 stopBestEffort 超时 detach 的异常路径上增长，每次一条告警。
    std::vector<PpeTask*> quarantine_;

    // 见 InferenceMode：false 时本对象只做"解码 + 显示 + 取帧"，
    // tasks_/slotQueues_/dmaBufferPool_ 全都不分配。
    bool inferenceEnabled_ = true;

    // ===== 检测框时序平滑 =====
    // 每 3 帧才做一次推理，非推理帧直接复用上一轮结果会导致框"跳"。
    // BoxSmoother 维护浮点精度的显示坐标，每帧向最新检测目标做指数平滑，
    // 视觉上框匀速滑到新位置而非瞬移。仅影响绘制，报警/围栏仍用原始坐标。
    struct BoxTrack {
        float dx, dy, dw, dh;
        float tx, ty, tw, th;
        int cls_id = -1;
        float prop = 0;
        int fade = 0;
    };
    struct BoxSmoother {
        std::vector<BoxTrack> tracks;
    };
    std::vector<BoxSmoother> boxSmoother_;

    // ===== 登高守护：每通道一个跨帧状态机 =====
    // 只在本通道同时挂了梯子类模型与人员类模型时推进（角色按类名子串识别，
    // 与参考实现 pick_classes 同口径）；只被解码线程访问，无需加锁。
    ladderguard::Tracker ladderGuard_;

    // ===== 动火监护：每通道一个跨帧状态机 =====
    // 明火类模型（类名含 fire/smoke/flame）与人模型同时挂载时推进；
    // 判据 = 明火在场且人数不足参数门槛，持续 grace 后升 ALARM。
    fireguard::Tracker fireGuard_;

    // ===== 守护跨槽缓存（审计 P1-4）=====
    // 两槽推理耗时不同，结果经常落在不同解码迭代弹出；旧口径要求"同一迭代、
    // 时间戳严格相等"才配对，错帧批次被 tryPop 消费即丢，状态机可能永不推进
    // （登高/动火漏报）。改为每个角色缓存最新一批 (ts, 框)，配对判据放宽为
    // "两侧都有结果且时间戳差 ≤ 容差"，并用推进游标保证同一批只推进一次。
    // 只被本通道解码线程访问，无需加锁（与 ladderGuard_ 同一口径）。
    struct GuardCache {
        long ts = -1;                                        // 最新批次的 od.time（epoch 纳秒）
        std::vector<ladderguard::Box> ladders;
        std::vector<ladderguard::Box> persons;
        std::vector<fireguard::Box> fires;
        std::vector<fireguard::Box> firePersons;
    };
    GuardCache guardLadderCache_, guardPersonCache_, guardFireCache_;
    long guardAdvancedTs_ = -1;   // 登高状态机已推进到的批次（两侧取新，epoch 纳秒）
    long fireAdvancedTs_ = -1;    // 动火状态机同上

    // ===== 围栏事件表（进入沿触发）=====
    // 每个元素 = 一次进行中的围栏违规事件，记最近一次命中时的框与时刻。
    //   框用模型 640 空间（与围栏候选的 det.box 同口径，跨帧可直接算 IoU），
    //   时刻用 steady_clock 纳秒（只与自身做差，不与报警里的 epoch 时间混用）。
    // 命中已有事件 → 只续期，不再报警；匹配不上 → 视为"刚进入违规状态"，报警并新建事件；
    // 连续 kFenceTrackKeepNs 没被命中 → 认为人已离开，事件结束，再进来算新事件。
    // 只被本通道解码线程访问，无需加锁（与 boxSmoother_ 同一口径）。
    //
    // role 是这张表能同时管两种事件的关键：闯入（禁区）与离岗（岗区域）是两个
    //   独立事件，IoU 匹配时必须先比角色再算重叠 —— 同一个人的闯入 track 若被
    //   他的离岗命中"续期"掉，此后这条通道的离岗报警会永久静默，且不报错。
    struct FenceInsideTrack {
        QString fenceId;
        int version = 0;
        int shapeIndex = -1;
        float x, y, w, h;
        long long lastHitNs = 0;
        geofence::FenceRole role = geofence::FenceRole::Forbidden;
    };
    std::vector<FenceInsideTrack> fenceTracks_;

    // ===== 视频录制 =====
    // 硬件编码环形缓冲区录制器：用 shared_ptr 持有，ClipWriter 的延迟 dump
    // 任务各持一份引用，因此本对象析构不会让后台线程摸到已释放的编码器。
    std::shared_ptr<VideoRecorder> videoRecorder_;
    RecorderConfig recordingCfg_;                  // 录制参数（start() 前注入）

    // ===== 帧捕获（供智能识别 QR/OCR 按需取帧）=====
    // 解码线程每帧在 emit frameReady 之后更新，消费者只读、不入队、不复制。
    // ptr 指向 dst_bufs[back_buf] 的 DRM mmap 区域：仅解码线程写，且只有双缓冲，
    // 所以一次取用必须在接下来约两帧内读完（约束写在 captureCurrentFramePtr 上）。
    // stop() 里统一置空，避免解码线程退出后消费者摸到已释放的缓冲区。
    mutable std::atomic<int> captureW_{0};
    mutable std::atomic<int> captureH_{0};
    mutable std::atomic<int> captureStride_{0};
    mutable std::atomic<const uint8_t*> capturePtr_{nullptr};
};

#endif
