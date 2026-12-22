#include "plan_alarms.h"
#include <QHash>
// ============================================================================
// alarm_manager.cpp - 报警管理器实现
// ============================================================================
//
// 作用：
//   管理报警的生成、存储、去重和通知。
//   是整个报警系统的核心组件，连接检测层和存储/展示层。
//
// 核心功能：
//   1. ingest(): 接收检测结果，判断是否需要生成报警
//   2. storeAndNotify(): 存储报警到内存+数据库，并通知UI更新
//   3. 去重限流：同通道同类目标在限流窗口内只报一次
//   4. 报警类别过滤：只有配置的类别才触发报警
//
// 报警生成完整流程：
//   ┌──────────────────────────────────────────────────────────────┐
//   │  ffmpeg_video_decoder.cpp::decodeLoop()                     │
//   │  │                                                          │
//   │  ├── 每3帧做一次YOLO检测（每个槽位一路模型）                │
//   │  │                                                          │
//   │  ├── 逐槽位 ingest(channel, od, slotCtx)   → 普通检测报警   │
//   │  │   ├── 按该槽位模型的报警类别判定 + 轨迹闸门确认沿        │
//   │  │   └── 顺手收集本帧围栏候选（类别 = geofence.alarmClass） │
//   │  │                                                          │
//   │  ├── 槽位循环结束后，一次通道级合并围栏判定                 │
//   │  │   └── 几何命中 → ingestFenceAlarm()（独立 10 秒窗口）    │
//   │  │                                                          │
//   │  └── AlarmManager::storeAndNotify(newAlarms)                │
//   │  │   ├── 添加到内存 alarms_ 列表（最多1000条）              │
//   │  │   ├── AlarmDAO::insertAlarms() → 写入SQLite数据库        │
//   │  │   └── emit alarmGenerated() → 通知UI显示报警             │
//   └──────────────────────────────────────────────────────────────┘
//
// 类别判定的两个入口（历史易混淆）：
//   - 普通报警：只看该槽位模型的 alarm_class 列表（SlotContext.alarmClasses，值来自
//     config.json 的 video.models[<模型库id>].alarm_class）。
//   - 围栏报警：FenceManager 的 geofence.alarmClass 单值，判定走几何命中。
//   两者各用自己的限流窗口（2 秒检测限流 / geofence.throttleSeconds 围栏限流），互不影响。
//
// ============================================================================

#include "alarm_manager.h"
#include "alarm_media_prune.h"
#include "alarm_labels.h"   // ruleNameOf()：规则名与 Pad 出门口共用同一张表
#include "perf_probe.h"
#include "ConfigManager.h"
#include "construction_session.h"
#include "database_manager.h"
#include "alarm_dao.h"
#include "detection_dao.h"
#include <QDateTime>
#include <QDate>
#include <QDebug>
#include <QElapsedTimer>
#include <QDir>
#include <QFileInfo>
#include <QJsonDocument>
#include <QSet>
#include <QStringList>
#include <QUuid>
#include <algorithm>   // ingest 里 std::max 兜底坐标倒置的异常框
#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

namespace {

// ============================================================================
// AlarmDbWriter - 报警落库后台线程
// ============================================================================
// 为什么需要：storeAndNotify() 原先在解码线程里同步执行 AlarmDAO::insertAlarms，
// 实测一批 41ms（SQLite 每次提交都要 fsync，WAL 也省不掉），这 41ms 里该通道不产帧。
// 移走它并没有消除"每秒卡一次"——板端实测剩下的间隔主要来自 4 路 17~23fps 的出帧
// 抖动本身；但解码线程被一次数据库提交堵住这件事，无论如何不该出现在取帧链路上。
//
// 语义保持不变：
//   - 只改"什么时候写"，不改"写什么"。insertAlarms 是 INSERT OR REPLACE 按 id 幂等，
//     程序退出时 AlarmManager::syncToDatabase() 还会把内存里的全量再补一遍，
//     所以队列即使没排干也不会丢报警。
//   - 单线程顺序消费，同一批次内顺序与原来一致；ClipWriter 在报警 +2s 后才做
//     attachVideoClip 的 UPDATE，队列延迟是毫秒级，不会反超。
//   - DatabaseManager 按线程分配连接，因此本线程内 new AlarmDAO 是安全的
//     （见 attachVideoClip 上方同样的说明）。
// ============================================================================
class AlarmDbWriter {
public:
    static AlarmDbWriter &get()
    {
        static AlarmDbWriter w;   // 首次提交时启动，进程内唯一
        return w;
    }

    // 入队后返回当前积压批数，调用方只用它做诊断
    int submit(const QVector<AlarmRecord> &batch)
    {
        int depth;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            for (const auto &record : batch) ++pending_[record.taskId];
            q_.emplace_back(batch);
            depth = static_cast<int>(q_.size());
        }
        cv_.notify_one();
        return depth;
    }

    bool settled(const QString &task)
    {
        std::lock_guard<std::mutex> lk(mtx_);
        return !pending_.contains(task) && !failed_.contains(task);
    }

private:
    AlarmDbWriter() { th_ = std::thread([this] { run(); }); }
    ~AlarmDbWriter()
    {
        {
            std::lock_guard<std::mutex> lk(mtx_);
            stop_ = true;
        }
        cv_.notify_all();
        if (th_.joinable()) th_.join();   // 退出前把已入队的都写完
    }

    void run()
    {
        for (;;) {
            QVector<AlarmRecord> batch;
            {
                std::unique_lock<std::mutex> lk(mtx_);
                cv_.wait(lk, [this] { return stop_ || !q_.empty(); });
                if (q_.empty()) {
                    if (stop_) return;
                    continue;
                }
                batch = std::move(q_.front());
                q_.pop_front();
            }
            AlarmDAO dao;   // 与 attachVideoClip 一致：后台线程里按次建 DAO
            const int written = dao.insertAlarms(batch);
            std::lock_guard<std::mutex> lk(mtx_);
            for (const auto &record : batch) {
                if (written != batch.size()) failed_.insert(record.taskId);
                if (--pending_[record.taskId] == 0) pending_.remove(record.taskId);
            }
        }
    }

    std::thread th_;
    std::mutex mtx_;
    std::condition_variable cv_;
    std::deque<QVector<AlarmRecord>> q_;
    QHash<QString,int> pending_;
    QSet<QString> failed_;
    bool stop_ = false;
};

} // namespace

int unresolvedPlanAlarms(const QString &taskId)
{
    if (taskId.isEmpty() || !AlarmManager::instance().isDatabaseInitialized() ||
        !AlarmDbWriter::get().settled(taskId)) return -1;
    const int count = AlarmDAO().unresolvedForTask(taskId);
    return AlarmDbWriter::get().settled(taskId) ? count : -1;
}

// 获取单例实例
// 使用静态局部变量实现线程安全的单例
AlarmManager &AlarmManager::instance()
{
    static AlarmManager mgr;
    // 注册自定义类型（用于 Qt 信号/槽跨线程传递）
    static const bool registered = []() {
        qRegisterMetaType<AlarmRecord>("AlarmRecord");
        return true;
    }();
    (void)registered;
    return mgr;
}

// ============================================================================
// 构造函数
// ============================================================================
// 只负责注册 Qt 元类型（见 instance()）；报警判定需要的类别信息全部由
// 解码器随检测结果传入（见 ingest 的槽位类名表/报警类别），本类不再自己读配置。
// ============================================================================
AlarmManager::AlarmManager(QObject *parent)
    : QObject(parent)
{
}

// ============================================================================
// 报警记录构造与检测明细（普通报警与围栏报警共用）
// ============================================================================

namespace {

// 单调时钟纳秒，与 kAlarmThrottleNs / 围栏节流窗口同量纲
long steadyNowNs()
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch()).count();
}

// 把 cls_id 翻成该槽位模型的类别名。V2 里每个模型的标签空间不同，
// 没有全局兜底表：越界就是 "cls_N"。
QString slotClassName(const AlarmManager::SlotContext &ctx, int clsId)
{
    if (clsId >= 0 && clsId < ctx.classNames.size())
        return ctx.classNames[clsId];
    return QString("cls_%1").arg(clsId);
}

// 组装一条报警记录。timestamp/alarmTime 的合法性兜底逻辑在此收敛：
// results.time 是推理管线透传的 epoch 纳秒，异常（0/越界）时退回当前墙钟。
AlarmRecord makeAlarmRecord(int channel, const object_detect_result &det,
                            const QString &className, long timeNs,
                            const QString &alarmType, int alarmLevel)
{
    AlarmRecord alarm;
    alarm.id = QUuid::createUuid().toString().remove('{').remove('}').remove('-');
    alarm.channel = channel;
    alarm.clsId = det.cls_id;
    alarm.className = className;
    alarm.confidence = det.prop;
    alarm.alarmType = alarmType;
    alarm.alarmLevel = alarmLevel;

    long ts = timeNs / 1000000LL;
    if (ts <= 0 || ts > 9999999999999LL)
        ts = QDateTime::currentMSecsSinceEpoch();
    alarm.timestamp = ts;

    QDateTime dt = QDateTime::fromMSecsSinceEpoch(ts);
    if (!dt.isValid() || dt.date().year() < 2020)
        dt = QDateTime::currentDateTime();
    alarm.alarmTime = dt.toString(Qt::ISODate);

    // create_time / update_time 在建行这一刻就写死，而不是留给 DAO 兜底或留着空串：
    // Pad 接口 v1 把 update_time 当**断线补漏的游标**（§3.8"按 updatedAt 过滤、增量必须
    // 包含新增报警"）。空 update_time 会让新报警被 `update_time >= 游标` 整批漏掉，
    // 对端重连后看不到刚才那几条。状态变更仍走各自的 UPDATE 把它往后推。
    alarm.createTime = alarm.alarmTime;
    alarm.updateTime = alarm.alarmTime;

    alarm.status = "pending";

    // 触发规则名与 §13.2.1 的 `rule` 对齐，取值只认 alarm_labels.cpp 那一张表。
    alarm.rule = alarm_labels::ruleNameOf(alarmType, className);

    // 施工信息在**产生这一刻**固化（不等到显示/上行时再回查会话）：
    // 退出登录后重传的那条报警，仍带着它产生时的施工信息。
    // 未登录时 snapshot 是空对象，两列都留空 ⇒ 门挡住的正是这里。
    const session::ConstructionInfo construction =
        session::ConstructionSession::instance().snapshot();
    alarm.workerName = construction.personName;
    // 施工计划身份（v1 的 taskId）＝二维码里的 plan.taskId（B2 定案：对外只叫 taskId）
    alarm.taskId = construction.taskId;
    if (!construction.raw.isEmpty() || !construction.taskId.isEmpty()) {
        alarm.constructionJson = QString::fromUtf8(
            QJsonDocument(construction.toJson()).toJson(QJsonDocument::Compact));
    }
    return alarm;
}

// 触发报警的检测数据写入 detections 表（只存报警相关的那一条，节省空间；
// 开关为 config.json 的 database.storeDetections）。
// slot 透传到 singleResult.id，落库后是 detections.frame_id 列。
void storeDetectionDetail(int channel, const object_detect_result &det,
                          const QStringList &classNames, long timeNs, int slot)
{
    if (!ConfigManager::instance().storeDetections() ||
        !DatabaseManager::instance().database().isOpen()) {
        return;
    }
    DetectionDAO detDao;
    object_detect_result_list singleResult;
    singleResult.time = timeNs;
    singleResult.id = slot;
    singleResult.count = 1;
    singleResult.results[0] = det;
    detDao.insertFromDetectResult(channel, singleResult, classNames);
}

} // namespace

// ============================================================================
// makeWindowedAlarm: 围栏/登高/动火共用的“限流 → 建记录 → 存明细”模板
// ============================================================================
// 三条路径的判定已由上游完成（进入沿/状态机），这里只做同一种后处理；
// 空 optional 表示窗口未开，本次不产生报警。锁内完成所有共享状态读写。
// ============================================================================
std::optional<AlarmRecord> AlarmManager::makeWindowedAlarm(const QString &windowKey,
                                                           long windowNs,
                                                           int channel,
                                                           const object_detect_result &det,
                                                           const QString &className,
                                                           const SlotContext &ctx,
                                                           long timeNs,
                                                           const QString &alarmType)
{
    const long steadyNow = steadyNowNs();
    QMutexLocker lock(&mutex_);
    if (steadyNow - lastAlarmTime_.value(windowKey, 0) < windowNs)
        return std::nullopt;

    lastAlarmTime_[windowKey] = steadyNow;

    AlarmRecord alarm = makeAlarmRecord(channel, det, className, timeNs,
                                        alarmType,
                                        ConfigManager::instance().alarmLevel(alarmType));
    alarm.modelVersion = ctx.modelVersion;
    storeDetectionDetail(channel, det, ctx.classNames, timeNs, /*slot=*/-1);
    return alarm;
}

// ============================================================================
// 这是报警系统的入口函数，由解码线程调用。
//
// ============================================================================
// ingest: 接收检测结果，判断是否需要生成报警
// ============================================================================
// 这是普通检测报警的入口函数，由解码线程按槽位调用。
//
// 参数：
//   - channel: 视频通道编号（0, 1, 2, ...）
//   - results: 检测结果列表（包含多个目标的类别、置信度、位置）
//   - ctx:     该槽位的类别名表 + 报警类别（由解码器构造，见 SlotContext）
//
// 返回：新生成的报警列表（未存储，由调用方决定何时存储）
//
// 处理流程：
//   1. 加锁保护共享数据（mutex_）
//   2. 遍历所有检测结果：
//      a. 将 cls_id 用 ctx.classNames 转换为类别名称（如 "person"、"helmet"）
//      b. 统计各类别检测次数（用于仪表盘展示）
//      c. 检查是否需要生成报警：
//         - 类别必须在该槽位模型的报警类别列表内（ctx.alarmClasses，空=只画框不报警）
//         - 同通道同槽位同类别必须超过限流间隔（2秒）
//      d. 创建 AlarmRecord 结构体
//   3. 返回新报警列表
//
// 线程安全：
//   - 整个函数在 mutex_ 保护下执行
//   - 只在解码线程调用，不存在竞争
//   - ctx 是调用方栈上的对象，本类不持有、不缓存，因此没有跨通道串配置的问题
//
// 围栏报警不在这里判定（围栏是通道级、跨槽位的几何判定，见 ingestFenceAlarm）。
//
// ============================================================================
QVector<AlarmRecord> AlarmManager::ingest(int channel, const object_detect_result_list &results,
                                         const SlotContext &ctx)
{
    QVector<AlarmRecord> newAlarms;
    // 限流窗口计时用单调时钟：results.time 源自 system_clock 墙钟纳秒，
    // NTP 校时/手动改时间发生**回拨**时 `results.time - last` 变负，
    // 恒小于窗口阈值 → 同键报警可被抑制数天。steady_clock 只增不减，
    // 与墙钟彻底解耦（lastAlarmTime_ 因此改存 steady 纳秒，仅内存态）。
    const long steadyNow = steadyNowNs();
    {
        QMutexLocker lock(&mutex_);
        totalDetections_ += results.count;

        // 级联槽位（= TaskConfig.result_id），仅用于区分限流键：
        // 不同模型恰好同类号时不应互相压制报警
        const int slot = results.id;

        // 轨迹闸门参数每批取一次（getter 自带非法值回落默认）。hits 的单位是
        // 推理批次数（解码循环每 3 帧推理一次），存活时长单位纳秒——双条件口径
        // 见 alarm_track_gate.h 文件头。
        alarmtrack::Params trackParams;
        trackParams.minHits = ConfigManager::instance().alarmTrackMinHits();
        trackParams.minAliveNs =
            (long long)(ConfigManager::instance().alarmTrackMinSeconds() * 1e9);
        trackParams.keepNs =
            (long long)(ConfigManager::instance().alarmTrackKeepSeconds() * 1e9);

        for (int i = 0; i < results.count; i++) {
            const object_detect_result &det = results.results[i];
            const QString className = slotClassName(ctx, det.cls_id);

            // 统计各类别检测次数
            classCount_[className]++;

            // 报警类别是"模型的参数"：空 = 这个模型只画框不报警；多选时命中其一即报
            if (ctx.alarmClasses.isEmpty() || !ctx.alarmClasses.contains(className))
                continue;

            // ===== 判定两层：轨迹闸门（每事件一条）→ 2 秒全局窗口兜底 =====
            // 此前只有第二层：同一目标持续违规时每 2 秒重报一条。现在报警类别的
            // 检出先进 alarmtrack::Gate 做跨批 IoU 关联，命中数/存活时长达标的
            // "确认沿"才走到这一步（语义对齐 cigarette 跟踪 demo 的事件记录）。
            // key 格式: "通道:槽位:类别ID"，如 "0:1:0" 表示通道 0、级联第 2 槽的 cls_0。
            // 槽位入键后，不同模型恰好同类号（helmet cls_1 与 vest cls_1）
            // 不再互相压制报警。
            const QString key = QString("%1:%2:%3").arg(channel).arg(slot).arg(det.cls_id);
            // 兜底窗口是否开着作为 allowRecord 传给闸门：窗口不开时轨迹照常
            // 推进但**不置 recorded**，确认沿留作"未消耗"、下一批重试——同 demo
            // 的 cooldown 拦截不烧事件。
            const bool windowOpen =
                steadyNow - lastAlarmTime_.value(key, 0) >= kAlarmThrottleNs;
            const alarmtrack::Box trackBox{
                (float)det.box.left, (float)det.box.top,
                (float)std::max(0, det.box.right - det.box.left),
                (float)std::max(0, det.box.bottom - det.box.top)};
            // 闸门的分区键与限流键一一对应；用三元组而非十进制拼接，槽位或
            // 类别号超过 1000 时也不会撞键。
            const alarmtrack::TrackKey trackKey{channel, slot, det.cls_id};
            if (!alarmTrackGate_.observe(trackKey, trackBox, steadyNow, trackParams,
                                         windowOpen))
                continue;  // 未确认的候选 / 已记录过 / 同一目标还在违规状态里
            lastAlarmTime_[key] = steadyNow;  // 记录本次报警的单调时钟值

            AlarmRecord alarm = makeAlarmRecord(channel, det, className, results.time,
                                                QStringLiteral("detection"),
                                                ConfigManager::instance().alarmLevel(QStringLiteral("detection")));
            alarm.modelVersion = ctx.modelVersion;

            // 调试输出
            qDebug() << "AlarmManager: Creating alarm - id:" << alarm.id
                     << "timestamp:" << alarm.timestamp
                     << "alarmTime:" << alarm.alarmTime
                     << "channel:" << alarm.channel
                     << "className:" << alarm.className;

            newAlarms.append(alarm);
            storeDetectionDetail(channel, det, ctx.classNames, results.time, slot);
        }
    }
    return newAlarms;
}

// ============================================================================
// ingestFenceAlarm: 电子围栏报警（闯入禁区 / 离岗）
// ============================================================================
// 由解码线程的"通道级合并围栏判定"对每个**新进入违规状态**的目标调用。与 ingest 不同：
//   - 类别不做匹配（能调到这里，说明调用方已按 geofence.alarmClass 选好类别、
//     判定该目标违规，并且已用 IoU 事件表判定这不是"同一个人还在违规状态里"），
//     本函数只负责限流与建记录；
//   - 限流走独立窗口 geofence.throttleSeconds（默认 10 秒），键
//     "通道:fence:角色:类别名"。用类名而非 "槽位:cls_id"，配置重排槽位后仍稳定；
//     **角色必须在键里**，否则同一个人先闯入禁区再被判离岗时，第二条会被第一条的
//     窗口吞掉——两种报警共用一个窗口就等于只有一种报得出来。
//   - alarmType 按角色分："fence_in"（闯入禁区）/ "fence_out"（离岗）。下游
//     AlarmDAO 按 alarmType 前缀 "fence" 恢复 isFenceAlarm，报警列表按它出中文文案，
//     上行报文原样把 alarm_type 发给对端。
//     "一次事件报一条"由调用方的进入沿判定保证，这个窗口是它之下的兜底：
//     框抖碎成多个事件、或两个人几乎同时违规时，最多 10 秒出一条。
//   历史：再之前是按每帧一条入库（bypassThrottle=true），40 秒出三百多条，已不可用。
//
// 统计（totalDetections_/classCount_）不在这里累加：同一批检测结果已经由
// 该槽位的 ingest 计过一次，围栏路径只补报警记录。
// ============================================================================
QVector<AlarmRecord> AlarmManager::ingestFenceAlarm(int channel, const object_detect_result &det,
                                                   const SlotContext &ctx, long timeNs,
                                                   geofence::FenceRole role,
                                                   const FenceContext &fence, bool trackedEntry)
{
    QVector<AlarmRecord> newAlarms;
    const QString className = slotClassName(ctx, det.cls_id);
    const QString roleTag = QString::fromLatin1(
            role == geofence::FenceRole::Workzone ? "out" : "in");
    const long windowNs = (long)ConfigManager::instance().geofenceThrottleSeconds()
                              * 1000000LL * 1000LL;
    const QString fenceType = QStringLiteral("fence_") + roleTag;
    const QString key = QString("%1:fence:%2:%3").arg(channel).arg(roleTag).arg(className);

    const std::optional<AlarmRecord> recorded =
        makeWindowedAlarm(key, trackedEntry ? 0 : windowNs, channel, det, className, ctx, timeNs, fenceType);
    if (!recorded)
        return newAlarms;   // 节流窗口内：进入沿抖动或多人几乎同时违规，只留第一条

    AlarmRecord alarm = *recorded;
    alarm.isFenceAlarm = true;
    // 溯源：哪条围栏、哪个版本、命中哪个区域（离岗没有单一责任形状，regionId 留空）
    alarm.fenceId = fence.fenceId;
    alarm.fenceVersion = fence.version;
    alarm.regionId = fence.regionId;

    qDebug() << "AlarmManager: Creating fence alarm - id:" << alarm.id
             << "channel:" << alarm.channel
             << "type:" << alarm.alarmType
             << "className:" << alarm.className
             << "windowSeconds:" << (trackedEntry ? 0 : windowNs / 1000000000.0);

    newAlarms.append(alarm);
    return newAlarms;
}

// ============================================================================
// ingestLadderAlarm: 登高守护报警（梯上有人、梯下无人看护）
// ============================================================================
// 调用方（解码线程的 ladderguard::Tracker）已走完 grace 宽限并确认是"进入 ALARM
// 的沿"，本函数只负责限流与建记录，口径与 ingestFenceAlarm 一致：
//   - 类别不做匹配，className 由 ctx.classNames 翻出（调用方填 ladder_no_spotter）；
//   - 限流键带梯子身份：两把梯子同时违规互不压制；同一把梯子消警后再违规时
//     已出 2 秒窗口，算新事件；
//   - 统计不在这里累加（人员框已由该槽位的 ingest 计过）。
// ============================================================================
QVector<AlarmRecord> AlarmManager::ingestLadderAlarm(int channel, const object_detect_result &det,
                                                     const SlotContext &ctx, long timeNs,
                                                     int guardId)
{
    QVector<AlarmRecord> newAlarms;
    const QString className = slotClassName(ctx, det.cls_id);
    const QString type = QStringLiteral("ladder_no_spotter");
    const QString key = QString("%1:ladder:%2").arg(channel).arg(guardId);

    const std::optional<AlarmRecord> recorded =
        makeWindowedAlarm(key, kAlarmThrottleNs, channel, det, className,
                          ctx, timeNs, type);
    if (!recorded)
        return newAlarms;

    AlarmRecord alarm = *recorded;
    qDebug() << "AlarmManager: Creating ladder guard alarm - id:" << alarm.id
             << "channel:" << alarm.channel
             << "guard:" << guardId
             << "className:" << alarm.className;

    newAlarms.append(alarm);
    return newAlarms;
}

// ============================================================================
// ingestFireAlarm: 动火监护报警（动火作业现场不足两人）
// ============================================================================
// 口径与 ingestLadderAlarm 一致：状态机走完宽限、只在进入 ALARM 的沿调用；
// 本函数只做限流与建记录。className 固定 fire_no_watcher（与 fire/smoke 的
// 普通检测报警分开），所以 Pad/列表上看到的是"动火无人监护"而不是"明火"。
// ============================================================================
QVector<AlarmRecord> AlarmManager::ingestFireAlarm(int channel, const object_detect_result &det,
                                                   const SlotContext &ctx, long timeNs)
{
    QVector<AlarmRecord> newAlarms;
    const QString className = slotClassName(ctx, det.cls_id);
    const QString type = QStringLiteral("fire_no_watcher");
    const QString key = QString("%1:fire").arg(channel);

    const std::optional<AlarmRecord> recorded =
        makeWindowedAlarm(key, kAlarmThrottleNs, channel, det, className,
                          ctx, timeNs, type);
    if (!recorded)
        return newAlarms;

    AlarmRecord alarm = *recorded;
    qDebug() << "AlarmManager: Creating fire guard alarm - id:" << alarm.id
             << "channel:" << alarm.channel
             << "className:" << alarm.className;

    newAlarms.append(alarm);
    return newAlarms;
}

// ============================================================================
// storeAndNotify: 存储报警记录并通知界面
// ============================================================================
// 这是报警系统的出口函数，由解码线程调用。
//
// 流程：
//   1. 加锁，将新报警添加到内存列表 alarms_
//   2. 限制报警数量（最多 1000 条，超出时从头部 removeFirst 淘汰最旧的，
//      FIFO 环形语义；removeFirst 为 O(n) 搬移，但容量小且报警低频，可接受）
//   3. 解锁（避免发信号时死锁）
//   4. 写入 SQLite 数据库（通过 AlarmDAO）
//   5. 发送 alarmGenerated 信号通知UI显示新报警
//   6. 发送 statsUpdated 信号通知UI刷新统计数据
//
// 线程安全：
//   - alarms_ 的读写在 mutex_ 保护下
//   - 信号/槽跨线程时自动排队（AlarmRecord 已 qRegisterMetaType），Qt 保证线程安全
//   - 先解锁再发信号，避免信号槽同步回调重入本管理器取锁而死锁
//
// 注意：
//   - 如果数据库未初始化（dbInitialized_=false），只存内存不写数据库
//   - 截图路径 imagePath 已由调用方（ffmpeg_video_decoder）填充
//
// ============================================================================
void AlarmManager::storeAndNotify(const QVector<AlarmRecord> &alarms)
{
    {
        QMutexLocker lock(&mutex_);
        for (const AlarmRecord &a : alarms) {
            alarms_.push_back(a);
        }
        // 限制报警数量，最多保留 1000 条
        // 避免内存无限增长
        while (alarms_.size() > 1000) {
            alarms_.pop_front();  // 删除最早的报警 (O(1) for deque)
        }
    } // 解锁后再发信号，避免死锁

    // 写入数据库：交给后台线程，解码线程只入队（见 AlarmDbWriter 注释）
    if (dbInitialized_ && !alarms.isEmpty()) {
        const int depth = AlarmDbWriter::get().submit(alarms);
        if (perfProbe() && depth > 4) {
            qWarning() << "[PROBE] AlarmDbWriter backlog" << depth << "batches";
        }
    } else if (!dbInitialized_) {
        qWarning() << "AlarmManager: Database not initialized, alarms not saved";
    }

    // 通知界面更新
    for (const AlarmRecord &alarm : alarms)
        emit alarmGenerated(alarm);  // 发送报警信号
    emit statsUpdated();  // 发送统计更新信号
}

// ============================================================================
// attachVideoClip: 报警视频片段落盘后回填 videoPath
// ============================================================================
// 由 ClipWriter 后台线程调用（报警后 2 秒），此时 storeAndNotify 早已完成，
// 所以这里的 UPDATE 必然能命中已存在的行。
//
// 内存按"扫到的改"、DB 按"传入的改"：内存列表只留最近 1000 条，
// 若某条已被挤出内存，它在 DB 里的记录仍然应该拿到视频路径。
// DatabaseManager 为每个线程分配独立连接，因此后台线程里 new AlarmDAO 是安全的。
//
// webPath（.mp4 副本）只往下游信号里带，不进 DB 也不进内存记录：那两个字段是界面与
// 报警详情用来定位本地文件的，换成副本路径会让点开报警找不到图旁边那段视频。
// ============================================================================
void AlarmManager::attachVideoClip(const QStringList &alarmIds, const QString &videoPath,
                                   const QString &webPath)
{
    if (alarmIds.isEmpty() || videoPath.isEmpty()) return;

    {
        QMutexLocker lock(&mutex_);
        for (auto &a : alarms_) {
            if (alarmIds.contains(a.id)) {
                a.videoPath = videoPath;
            }
        }
    }

    if (dbInitialized_) {
        AlarmDAO dao;
        for (const QString &id : alarmIds) {
            dao.updateVideoPath(id, videoPath);
        }
    }

    // 只是"通知"，不改上面的 UPDATE 行为：报警上行的第二段（片段）靠这一刻才拿到路径
    emit videoClipAttached(alarmIds, videoPath, webPath);
}

void AlarmManager::reportVideoClipSkipped(const QStringList &alarmIds, const QString &reason)
{
    if (alarmIds.isEmpty()) {
        return;
    }
    emit videoClipSkipped(alarmIds, reason);
}

// 设置通道在线状态
void AlarmManager::setChannelOnline(int channel, bool online)
{
    QMutexLocker lock(&mutex_);
    if (online)
        onlineChannels_.insert(channel);
    else
        onlineChannels_.remove(channel);
}

// 这一路在不在线（v1 §6/§7 的 status 判据）
bool AlarmManager::isChannelOnline(int channel) const
{
    QMutexLocker lock(&mutex_);
    return onlineChannels_.contains(channel);
}

// 获取在线通道数量
int AlarmManager::onlineChannelCount() const
{
    QMutexLocker lock(&mutex_);
    return onlineChannels_.size();
}

// 设置是否启用截图
void AlarmManager::setScreenshotsEnabled(bool on)
{
    screenshotsOn_.store(on);
}

// 检查是否启用截图
bool AlarmManager::screenshotsEnabled() const
{
    return screenshotsOn_.load();
}

// 获取所有报警记录
QVector<AlarmRecord> AlarmManager::alarms() const
{
    QElapsedTimer probe; probe.start();
    QMutexLocker lock(&mutex_);
    const qint64 waitMs = probe.elapsed();
    QVector<AlarmRecord> result;
    result.reserve(alarms_.size());
    for (const auto &a : alarms_) {
        result.append(a);
    }
    // 卡顿探针：锁等待 = 解码线程持锁写库时 GUI 线程被挡住的时长
    if (perfProbe() && (waitMs > 10 || probe.elapsed() > 20)) {
        qWarning() << "[PROBE] AlarmManager::alarms() lockWait" << waitMs
                   << "ms total" << probe.elapsed() << "ms size" << result.size();
    }
    return result;
}

// 获取报警总数
int AlarmManager::alarmCount() const
{
    QMutexLocker lock(&mutex_);
    return alarms_.size();
}

// 获取未确认的报警数量
int AlarmManager::unacknowledgedCount() const
{
    QMutexLocker lock(&mutex_);
    int count = 0;
    for (const auto &a : alarms_) {
        if (a.status == "pending") count++;
    }
    return count;
}

// 确认所有报警（将所有报警标记为已确认）
void AlarmManager::acknowledgeAll()
{
    {
        QMutexLocker lock(&mutex_);
        for (auto &a : alarms_) {
            // false_alarm 也是终态（§3.7"终态不能回退"）：把它收进 rectified
            // 等于撤销误报标记、污染误报统计，Pad 还会收到一帧状态倒退的 alarm_update。
            if (a.status != "rectified" && a.status != "disposed"
                && a.status != "false_alarm") {
                a.status = "rectified";
                a.updateTime = QDateTime::currentDateTime().toString(Qt::ISODate);
            }
        }
    }
    // 一条 UPDATE 收掉库里全部未确认。原先这里是"遍历内存 1000 条 → 逐条 UPDATE"：
    // 实测库里 27858 条 pending，按钮点下去只改了 1000 条，其余照旧弹未确认角标。
    if (dbInitialized_) {
        AlarmDAO dao;
        dao.acknowledgeAllPending();
    }
    emit statsUpdated();
    // 这里**故意不发** alarmStatusChanged：这一条是"一句 UPDATE 收掉库里全部未确认"，
    // 改成逐条发就等于给 Pad 一次推几千帧 alarm_update（而且要先查出那几千个 id）。
    // 这些行的状态由下一次 sync_result 拉平——P1-2 修好之后那条路才是真的通的。
    // 单条确认/误报走 alarm_update，见 acknowledgeAlarmById 与 markAsFalsePositiveById。
}

// 确认单条报警（标记为已确认）
// 按下标版现在只做「取下标 → 转交 ById」：状态守卫和顺序（库优先）只有一处实现，
// 这里再写一遍就是第二个会漏守卫的副本（2026-12-08 审查 §1 同源问题）。
bool AlarmManager::acknowledgeAlarm(int index)
{
    QString id;
    {
        QMutexLocker lock(&mutex_);
        if (index < 0 || index >= static_cast<int>(alarms_.size())) {
            return false;
        }
        id = alarms_[index].id;
    }
    if (id.isEmpty()) return false;
    return acknowledgeAlarmById(id);
}

// 清空所有报警
void AlarmManager::clearAlarms()
{
    {
        QMutexLocker lock(&mutex_);
        alarms_.clear();
    }
    // 清空数据库
    if (dbInitialized_) {
        AlarmDAO dao;
        dao.clearAll();
    }
    emit statsUpdated();
}

// 删除单条报警（用于误报标记）
bool AlarmManager::removeAlarm(int index)
{
    QString id;
    {
        QMutexLocker lock(&mutex_);
        if (index < 0 || index >= static_cast<int>(alarms_.size())) {
            return false;
        }
        id = alarms_[index].id;
        alarms_.erase(alarms_.begin() + index);
    }
    // 从数据库删除
    if (dbInitialized_ && !id.isEmpty()) {
        AlarmDAO dao;
        dao.remove(id);
    }
    return true;
}

// 标记为误报
bool AlarmManager::markAsFalsePositive(int index)
{
    QString id;
    {
        QMutexLocker lock(&mutex_);
        if (index < 0 || index >= static_cast<int>(alarms_.size())) {
            return false;
        }
        id = alarms_[index].id;
    }
    if (id.isEmpty()) return false;
    // 转交 ById：三个处置人参数留空 = 该列不动，与旧行为一致
    return markAsFalsePositiveById(id);
}

// 确认单条报警（按ID，标记为已确认）- 推荐使用
// 顺序：库优先（2026-12-08 审查 §1 高危）。DAO 侧的 UPDATE 现在带终态守卫并回三态，
// 这里按三态决定要不要动内存：
//   - Written  → 库里改成了，内存副本跟着改；
//   - NotFound → 库里查不到这条，通常是它还排在 AlarmDbWriter 队列里（内存已有、库未落）。
//                这种情况以内存为准是对的，否则刚产生的报警点「已确认」会没反应；
//   - Rejected → 库里已是 disposed/false_alarm。**内存一律不动、信号一律不发**：
//                内存副本一旦回退成 rectified，关机 syncToDatabase() 的 INSERT OR REPLACE
//                会把 Pad 落进去的处置人/处置时间/整改照片整行盖掉（伪造一次没发生过的处置）。
bool AlarmManager::acknowledgeAlarmById(const QString &id)
{
    if (id.isEmpty()) return false;

    bool dbWritten = false;
    if (dbInitialized_) {
        AlarmDAO dao;
        const AlarmDAO::WriteOutcome outcome = dao.tryUpdateStatus(id, "rectified");
        if (outcome == AlarmDAO::WriteOutcome::Rejected) return false;
        dbWritten = (outcome == AlarmDAO::WriteOutcome::Written);
    }
    bool foundInRam = false;
    {
        QMutexLocker lock(&mutex_);
        for (auto &a : alarms_) {
            if (a.id == id) {
                a.status = "rectified";
                a.updateTime = QDateTime::currentDateTime().toString(Qt::ISODate);
                foundInRam = true;
                break;
            }
        }
    }
    // 库是权威，所以写库**不以"内存里找得到"为前提**：alarms_ 只留最近 1000 条，
    // 而报警列表现在能翻到几万行之外的历史行。沿用旧的 `if (found)` 闸门，
    // 结果就是点老报警的「已确认」什么都没发生、界面重载后状态照旧 —— 静默失效。
    emit statsUpdated();
    const bool changed = foundInRam || dbWritten;
    // 报告 P1-1：状态写成功了就发一条带记录的信号，Pad 靠它把那条从 PENDING 换成
    // RECTIFIED。以前只有 statsUpdated，对端拿不到"是哪一条"，只能等下次重连补漏。
    if (changed) {
        const AlarmRecord snapshot = recordForId(id);
        if (!snapshot.id.isEmpty()) {
            emit alarmStatusChanged(snapshot);
        }
    }
    return changed;
}

// 删除单条报警（按ID）
// 审计 P3-15：先删库再删内存。旧实现只在 RAM 命中时才动库——内存环形窗口外
// 的老报警会"返回 false、库里那行也永远删不掉"。db 侧删 0 行无害，无条件执行。
bool AlarmManager::removeAlarmById(const QString &id)
{
    if (id.isEmpty()) return false;
    if (dbInitialized_) {
        AlarmDAO dao;
        dao.remove(id);
    }
    bool found = false;
    {
        QMutexLocker lock(&mutex_);
        for (auto it = alarms_.begin(); it != alarms_.end(); ++it) {
            if (it->id == id) {
                alarms_.erase(it);
                found = true;
                break;
            }
        }
    }
    return found;
}

// 标记为误报（按ID）- 推荐使用
bool AlarmManager::markAsFalsePositiveById(const QString &id, const QString &personId,
                                           const QString &personName,
                                           const QString &markedAtInternal)
{
    if (id.isEmpty()) return false;
    // 与 acknowledgeAlarmById 同一条顺序：库先判，Rejected 就到此为止。
    // 终态行被内存顶成 false_alarm 之后，关机回写会把 Pad 那次真实处置的记录盖掉，
    // 这是本函数以前最容易踩的一脚（UI 侧已经靠"终态行不铺按钮"绕开，Pad §4.3 没有那道墙）。
    bool dbWritten = false;
    if (dbInitialized_) {
        AlarmDAO dao;
        const AlarmDAO::WriteOutcome outcome =
            dao.tryMarkFalseAlarm(id, QString(), personId, personName, markedAtInternal);
        if (outcome == AlarmDAO::WriteOutcome::Rejected) return false;
        dbWritten = (outcome == AlarmDAO::WriteOutcome::Written);
    }
    bool foundInRam = false;
    {
        QMutexLocker lock(&mutex_);
        for (auto &a : alarms_) {
            if (a.id == id) {
                foundInRam = true;
                a.status = "false_alarm";
                a.updateTime = QDateTime::currentDateTime().toString(Qt::ISODate);
                // 只在真给了处置人时才覆盖：本机那条路径三个参数全空，
                // 无脑写空串会把 Pad 之前落进去的工号抹掉（内存副本会随关机回写进库）。
                if (!personId.isEmpty()) a.disposePersonId = personId;
                if (!personName.isEmpty()) a.disposeUserName = personName;
                if (!markedAtInternal.isEmpty()) a.disposeTime = markedAtInternal;
                break;
            }
        }
    }
    // 与 acknowledgeAlarmById 同理：内存窗口外的历史行也要能标误报。
    emit statsUpdated();
    // changed 的判据沿用改造前那条（内存命中**或**库里确实改成都算）：
    // 刚产生的报警可能还在 AlarmDbWriter 的队列里，库里查不到但内存里有，
    // 那种情况下判 false 会让本机「误报」按钮按下去没反应。
    // ⚠ 「库里这条已是终态」不再被 foundInRam 顶成 true —— 那正是本次要堵的洞，
    //   §4.3 的 409/2003 由 HTTP 路由先 queryById 判出，不依赖这里的返回值。
    const bool changed = foundInRam || dbWritten;
    if (changed) {
        const AlarmRecord snapshot = recordForId(id);
        if (!snapshot.id.isEmpty()) {
            emit alarmStatusChanged(snapshot);
        }
    }
    return changed;
}

// v1 §4.2 的处置入口：先改库、改成了才动内存副本，最后发信号
bool AlarmManager::disposeAlarmById(const QString &id, const QString &measure,
                                    const QString &remark, const QString &personId,
                                    const QString &personName, const QString &photoPathsJson,
                                    const QString &disposedAtInternal, int optionId, QString *err)
{
    if (id.isEmpty()) {
        if (err) *err = QString::fromUtf8("alarmId 是空的");
        return false;
    }
    if (!dbInitialized_) {
        if (err) *err = QString::fromUtf8("报警库没开，处置无法落库");
        return false;
    }
    bool dbOk = false;
    {
        AlarmDAO dao;
        // WHERE 里带了"非终态"那条守卫（见 AlarmDAO::dispose），所以库里已是 disposed /
        // false_alarm 的行返回 0 行 → 这里就是 false，处置不会被写进去。
        dbOk = dao.dispose(id, measure, personId, personName, remark, photoPathsJson,
                           disposedAtInternal, optionId);
    }
    if (!dbOk) {
        // 库里没改成，就**不动内存、也不发信号**。
        // 顺序为什么是"库优先"而不是像 acknowledgeAlarmById 那样两头各写各的：
        // 处置是一次有表单的写（照片已经落盘、Pad 已经把界面切成已处置了），
        // 让内存副本先动而库没跟上，关机时 syncToDatabase() 会把这份"没落库的处置"
        // 连带照片路径一起 INSERT OR REPLACE 进去——那等于伪造一次成功的处置。
        // 反过来（现在的写法）最坏只是这次没写成，对端拿到 500 重试即可。
        if (err) {
            *err = QString::fromUtf8("库里没有这条报警，或它已经是终态（disposed/false_alarm 不再改）");
        }
        return false;
    }
    {
        QMutexLocker lock(&mutex_);
        for (auto &a : alarms_) {
            if (a.id != id)
                continue;
            a.status = QStringLiteral("disposed");
            a.disposeResult = measure;
            // 0 是"这次没选内置项"，不是"改成没选过"：留原值，否则下面 syncToDatabase
            // 的 INSERT OR REPLACE 会把上一次处置的选项 id 冲没。
            if (optionId > 0)
                a.disposeOptionId = optionId;
            a.disposePersonId = personId;
            a.disposeUserName = personName;
            a.disposePhoto = photoPathsJson;
            a.disposeTime = disposedAtInternal.isEmpty()
                ? QDateTime::currentDateTime().toString(Qt::ISODate) : disposedAtInternal;
            if (!remark.isEmpty())
                a.remark = remark;
            a.updateTime = QDateTime::currentDateTime().toString(Qt::ISODate);
            break;
        }
    }
    emit statsUpdated();
    const AlarmRecord snapshot = recordForId(id);
    if (!snapshot.id.isEmpty())
        emit alarmStatusChanged(snapshot);   // §4.2 成功后广播 alarm_update
    return true;
}

// v1 §4.4 的已读入口：先改库、改成了才动内存副本，最后发信号（与 disposeAlarmById 同一顺序）
bool AlarmManager::markAlarmReadById(const QString &id, const QString &readAtInternal)
{
    if (id.isEmpty() || !dbInitialized_)
        return false;
    const QString now = QDateTime::currentDateTime().toString(Qt::ISODate);
    const QString candidate = readAtInternal.isEmpty() ? now : readAtInternal;
    bool dbOk = false;
    {
        AlarmDAO dao;
        // 库里那条 CASE WHEN 保证"保留最早"，所以重复上报同一句 readAt 是安全的空转
        dbOk = dao.markRead(id, candidate);
    }
    if (!dbOk)
        return false;   // 库里没这条：不报成功，也不发信号
    {
        QMutexLocker lock(&mutex_);
        for (auto &a : alarms_) {
            if (a.id != id)
                continue;
            // 内存侧同样"保留最早"：库里那条 CASE WHEN 是同一个判据，
            // 两处不一致就会出现"库里的已读比界面上的晚"这种对不上号的现象
            if (a.readTime.isEmpty() || a.readTime > candidate)
                a.readTime = candidate;
            a.updateTime = now;
            break;
        }
    }
    emit alarmStatusChanged(recordForId(id));   // §4.4 要边缘设备把已读同步给其他端
    return true;
}

// 取某条报警的当前记录（给 alarmStatusChanged 当载荷）
// 内存窗口里那份是刚改过的、最权威，优先用它；窗口外的历史行只能回库读一次。
AlarmRecord AlarmManager::recordForId(const QString &id)
{
    {
        QMutexLocker lock(&mutex_);
        for (const auto &a : alarms_) {
            if (a.id == id) {
                return a;
            }
        }
    }
    if (dbInitialized_) {
        AlarmDAO dao;
        return dao.queryById(id);
    }
    return AlarmRecord();
}

// 获取各类别检测统计
QMap<QString, int> AlarmManager::classStatistics() const
{
    QMutexLocker lock(&mutex_);
    return classCount_;
}

// 获取总检测次数
int AlarmManager::totalDetections() const
{
    QMutexLocker lock(&mutex_);
    return totalDetections_;
}

// 重置每日统计
void AlarmManager::resetDailyStats()
{
    QMutexLocker lock(&mutex_);
    totalDetections_ = 0;
    classCount_.clear();
}

// ============================================================================
// 数据库支持
// ============================================================================

// ============================================================================
// initDatabase: 初始化数据库连接
// ============================================================================
bool AlarmManager::initDatabase(const QString &dbPath)
{
    QMutexLocker lock(&mutex_);
    if (dbInitialized_) {
        return true;
    }

    if (DatabaseManager::instance().initialize(dbPath)) {
        dbInitialized_ = true;
        qInfo() << "AlarmManager: Database initialized:" << dbPath;
        return true;
    }

    qWarning() << "AlarmManager: Failed to initialize database";
    return false;
}

// ============================================================================
// loadAlarmsFromDatabase: 从数据库加载历史报警（程序启动时调用）
// ============================================================================
// 流程：
//   1. 通过 AlarmDAO 查询所有报警（按时间倒序）
//   2. 加锁，将数据库报警合并到内存列表（避免重复）
//   3. 去重逻辑：比较 id（UUID主键）
//   4. 限制总数量不超过 1000 条
//
// 使用场景：
//   - 程序启动时调用，恢复上次退出前的报警记录
//   - 重启后用户仍可查看所有状态的报警（包括已确认、已处置的）
//
// ============================================================================
void AlarmManager::loadAlarmsFromDatabase(int limit)
{
    if (!dbInitialized_) {
        return;
    }

    AlarmDAO dao;
    QVector<AlarmRecord> dbAlarms = dao.queryAll(limit);

    QMutexLocker lock(&mutex_);
    // 合并数据库报警到内存（用 hash 去重，O(n+m) 而非 O(n*m)）
    QSet<QString> existingIds;
    existingIds.reserve(alarms_.size());
    for (const AlarmRecord &a : alarms_) {
        existingIds.insert(a.id);
    }
    for (const AlarmRecord &alarm : dbAlarms) {
        if (!existingIds.contains(alarm.id)) {
            alarms_.push_back(alarm);
            existingIds.insert(alarm.id);
        }
    }

    // 限制报警数量
    while (alarms_.size() > 1000) {
        alarms_.pop_front();
    }

    qInfo() << "AlarmManager: Loaded" << dbAlarms.size() << "alarms from database";
}

// ============================================================================
// syncToDatabase: 同步内存报警到数据库（程序退出时调用）
// ============================================================================
// 将内存中所有报警记录批量写入数据库，确保不丢失。
//
// 使用场景：
//   - 程序正常退出时调用（main.cpp 的 cleanup 逻辑）
//   - 保证内存中的报警数据持久化
//
// 注意：必须先复制数据再解锁，避免与 DAO 的锁产生死锁
//
// ============================================================================
void AlarmManager::syncToDatabase()
{
    if (!dbInitialized_) {
        return;
    }

    QVector<AlarmRecord> alarmsCopy;
    {
        QMutexLocker lock(&mutex_);
        if (alarms_.empty()) {
            return;
        }
        alarmsCopy.reserve(alarms_.size());
        for (const auto &a : alarms_) {
            alarmsCopy.append(a);
        }
    } // 解锁后再调用 DAO

    AlarmDAO dao;

    // 写前闸门（2026-12-08 审查 §1 高危）：insertAlarms 是 INSERT OR REPLACE——整行覆盖。
    // 内存窗口只有最近 1000 条，只要其中任何一条的状态比库里旧（典型场景：Pad 已把某条
    // 处置成 disposed，而这条在内存里还停在 pending/rectified），退出回写就会把处置人、
    // 处置时间、整改照片一起抹掉，等于伪造一次"没被处置过"。库里已是终态的那些 id
    // 直接从本批剔除； ack/误报 两条入口现在也已经是"库优先"，这里是第二道保险。
    QStringList ids;
    ids.reserve(alarmsCopy.size());
    for (const AlarmRecord &a : alarmsCopy) ids.append(a.id);
    const QSet<QString> terminal = dao.terminalStatusIds(ids);
    if (!terminal.isEmpty()) {
        QVector<AlarmRecord> kept;
        kept.reserve(alarmsCopy.size());
        for (const AlarmRecord &a : alarmsCopy) {
            if (!terminal.contains(a.id)) kept.append(a);
        }
        qInfo() << "AlarmManager: syncToDatabase 跳过" << terminal.size()
                << "条库里已是终态（disposed/false_alarm）的报警，避免回写盖掉处置记录";
        alarmsCopy = kept;
        if (alarmsCopy.isEmpty()) {
            qInfo() << "AlarmManager: Synced 0 alarms to database";
            return;
        }
    }

    int64_t inserted = dao.insertAlarms(alarmsCopy);
    qInfo() << "AlarmManager: Synced" << inserted << "alarms to database";
}

// ============================================================================
// pruneAlarmMedia: 取路径 + 调判据 + 打日志
// ============================================================================
// 两道闸门（过期整目录、超上限只端大文件保缩略图）的判据本体在
// alarm_media_prune.cpp —— 那边 root / 上限 / "今天"全是入参，所以"过期两天 + 超上限"
// 这种组合能在离线用例里直接造出来，不必为了验证先写 4GB 文件。这里只保留出厂口径：
// 上限 4GB —— 4 路常驻硬编在报警密集的现场一天就能写出几十 GB（板端实测单段 1.2MB /
// 40 秒 12 段），分区写满会直接拖垮检测与落库主流程。
// ============================================================================
static const qint64 kAlarmMediaMaxBytes = 4LL * 1024 * 1024 * 1024;   // 4 GB

static void pruneAlarmMedia(int daysToKeep)
{
    const alarm_media::PruneResult pruned = alarm_media::pruneDayDirs(
        RuntimePaths::alarmsDir(), daysToKeep, kAlarmMediaMaxBytes);

    if (pruned.dayDirsRemoved > 0)
        qInfo() << "AlarmManager: alarm media day dirs dropped" << pruned.dayDirsRemoved;
    if (pruned.bigFilesRemoved > 0)
        qInfo() << "AlarmManager: alarm media over cap, dropped" << pruned.bigFilesRemoved
                << "big files, kept" << pruned.thumbnailsKept << "thumbnails";
}

// ============================================================================
// cleanOldData: 清理N天前的数据库数据 + 报警媒体文件
// ============================================================================
// 报警媒体目录 = data/alarms/yyyyMMdd/（抓拍图 + 视频片段，命名与归档同规则），
// 与 DB 里删掉的过期报警行一一对应，所以按同一个保留天数一起裁剪：
// 只留 DB，磁盘会被每天几十到上千个 1MB 级片段慢慢填满。
// ============================================================================
void AlarmManager::cleanOldData(int daysToKeep)
{
    pruneAlarmMedia(daysToKeep);

    if (!dbInitialized_) {
        return;
    }

    DatabaseManager::instance().cleanOldDetections(daysToKeep);
    DatabaseManager::instance().cleanOldAlarms(daysToKeep);
    qInfo() << "AlarmManager: Cleaned data older than" << daysToKeep << "days";
}

// ============================================================================
// resetThrottles: 退出登录时清空限流窗口（只动内存，不动 DB 与报警列表）
// ============================================================================
void AlarmManager::resetThrottles()
{
    QMutexLocker lock(&mutex_);
    const int keys = lastAlarmTime_.size();
    lastAlarmTime_.clear();
    // 轨迹闸门必须同清：只清窗口的话，重登后画面里的老轨迹还是 recorded 态，
    // 新目标一 IoU 撞上它，报警被静默吃掉——与围栏事件表踩过同一个坑。
    alarmTrackGate_.reset();
    qInfo() << "AlarmManager: throttle windows cleared (" << keys << "keys)";
}
