/**
 * @file ConfigManager_video.cpp
 * @brief 视频通道、流注册表、模型参数与任务配置。
 */

#include "ConfigManager.h"
#include "runtime_paths.h"
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <QHash>
#include <QDebug>
#include <QDir>
#include <QDateTime>
#include <QTextStream>

#include <algorithm>
#include <cerrno>
#include <cstdio>    // ::rename（配置原子替换，审计 P1-9）
#include <cstring>   // strerror
// 摄像头节点实探测（V4L2）
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <linux/videodev2.h>
#include "ConfigManager_p.h"


// ==========================================
// 通道配置（video.channels，数组下标即通道号 0..3）
// ==========================================
// 一个通道的全部信息都在这一条里（源/备注/开关/用哪些模型），
// 与 caichao 版 idge.json 的 channels[]+models[] 三层结构同构。
// 条目里的 "channel" 字段只给人看，程序按数组下标定通道。

// 取第 ch 个通道对象（0-based，越界返回空对象）

// 写回第 ch 个通道对象，数组不足则补到 ch+1 项
// 补出来的项是"空源 + enabled=true + 无模型"，读起来就是"这一路还没配"，
// 不会覆盖已有条目；补齐是为了让 channels[] 恒为 4 项、下标恒等于通道号。

// 修改第 ch 个通道对象的一个字段（读改写，保留其它字段）

/**
 * @brief 读第 ch 个通道的完整配置（一次加锁读全，避免多次取锁被中途改写）
 * @param ch 通道号，**0-based**；越界不报错，返回全默认值的 cfg
 *            （source/sourceId/note 空、enabled=true、modelIds 空）——
 *            调用方拿到"enabled=true 且 source 为空"要自己分辨"没配"与"配了空"
 * @note 解析口径：source/sourceId/每个模型 id 都做 trimmed()，所以 JSON 里写
 *       `" /dev/video0 "` 与 `"/dev/video0"` 等价；note **不 trim**（给人看的原文）。
 *       models 里的空串被直接丢弃，因此列表长度恒等于"真正配了的槽位数"，
 *       与 ModelRegistry::resolveChannelSlots() 的"紧凑下标=槽位号=0-based"约定对齐。
 * @note 缺键 = 该字段取结构体默认，enabled 缺键按 true（与 V1"四路全开"等价）。
 */
VideoChannelCfg ConfigManager::channelCfg(int ch) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    const QJsonObject obj = channelObjectAt(root_["video"].toObject(), ch);
    VideoChannelCfg c;
    c.source = obj["source"].toString().trimmed();
    c.sourceId = obj["source_id"].toString().trimmed();
    c.note = obj["note"].toString();
    c.enabled = obj["enabled"].toBool(true);  // 缺键=打开，与 V1"四路全开"等价
    for (const auto &v : obj["models"].toArray()) {
        const QString id = v.toString().trimmed();
        if (!id.isEmpty())
            c.modelIds.append(id);
    }
    return c;
}

QString ConfigManager::channelSource(int ch) const
{
    // 返回**解析后**的地址：界面/解码器要的从来就是"这一路要开什么"，
    // 而不是"内联那个键里写了什么"。注册表引用与内联两种写法在这一步合流。
    return resolveChannelSource(ch).url;
}

void ConfigManager::setChannelSource(int ch, const QString &source)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (ch < 0 || ch >= channelCount())
        return;
    // 写内联地址时同时清掉 source_id：source_id 优先于内联地址，
    // 那就是一个"看起来能改其实不生效"的假开关。
    QJsonObject video = root_["video"].toObject();
    QJsonObject obj = channelObjectAt(video, ch);
    obj["source"] = source.trimmed();
    obj["source_id"] = QString();
    if (!obj.contains("channel")) obj["channel"] = ch;
    writeChannelObject(video, ch, obj);
    root_["video"] = video;
}

QString ConfigManager::channelSourceId(int ch) const
{
    return channelCfg(ch).sourceId;
}

QString ConfigManager::channelInlineSource(int ch) const
{
    return channelCfg(ch).source;
}

void ConfigManager::setChannelSourceId(int ch, const QString &id)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (ch < 0 || ch >= channelCount())
        return;
    patchChannelField(root_, ch, QStringLiteral("source_id"), id.trimmed());
    // 内联 source 保留原值，便于在撤销流引用后继续使用该地址。
}

QString ConfigManager::channelNote(int ch) const
{
    return channelCfg(ch).note;
}

void ConfigManager::setChannelNote(int ch, const QString &note)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (ch < 0 || ch >= channelCount())
        return;
    patchChannelField(root_, ch, QStringLiteral("note"), note);
}

bool ConfigManager::channelEnabled(int ch) const
{
    return channelCfg(ch).enabled;
}

void ConfigManager::setChannelEnabled(int ch, bool enabled)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (ch < 0 || ch >= channelCount())
        return;
    patchChannelField(root_, ch, QStringLiteral("enabled"), enabled);
}

QStringList ConfigManager::channelModelIds(int ch) const
{
    return channelCfg(ch).modelIds;
}

/**
 * @brief 写第 ch 个通道的有序模型库 id 列表
 * @param ch 0-based；越界直接 return（不改内存，也不报错）
 * @param ids 顺序即级联槽位顺序（= result_id = 画面上的 M1/M2/…）
 * @note 写入前逐个 trimmed 并**丢空串 + 去重**（保留首次出现的顺序）：
 *       空串会在解析时变成一个"什么都不指向"的槽位，重复 id 会让同一个模型
 *       占两个推理任务、两份 NPU 上下文。所以这里传进去的条数可能小于 ids.size()，
 *       槽位号按过滤后的下标计算，与报警中的 result_id 对应。
 * @note 只改内存；本函数不判断"该路要不要重开"，那是设置页的职责
 *       （见 config/README.md 的"热更新分三级"）。
 */
void ConfigManager::setChannelModelIds(int ch, const QStringList &ids)
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (ch < 0 || ch >= channelCount())
        return;
    QJsonArray arr;
    for (const QString &id : ids) {
        const QString one = id.trimmed();
        if (!one.isEmpty() && !arr.contains(one))
            arr.append(one);
    }
    patchChannelField(root_, ch, QStringLiteral("models"), arr);
}

// ==========================================
// 视频流注册表（video.sources[]，通道用 source_id 引用）
// ==========================================
// 为什么要一张表：同一只摄像头/同一路 rtsp 常被几路通道共用（监控四路 + 智能识别扫码 +
// 点名拍照），地址写在各通道里就是"改一处漏三处"；而分辨率/帧率/输入格式是**流的属性**，
// 通道该只管"挂哪些模型"。键名沿用 caichao 版 idge.json 的驼峰（hardwareDecode/inputFormat/
// timeoutMs/reconnectMs），两份配置能直接对拷；本仓 gb28181 段也是驼峰，不算新规矩。
//
// 三层兜底（resolveChannelSource）：source_id 命中注册表 → 用它；否则内联 source 非空 →
// 按老语义当地址用；都没有 → 空 = 界面显示"视频待接入"。所以现网两份 config.json
// （root 与 build 目录，值都是内联地址）不改也照跑。
// 键名与 JSON 的映射集中在这两个函数里，别在别处再拼一遍字符串字面量。

/**
 * @brief VideoSourceCfg → JSON 对象（sourceFromJson 的逆操作，键名与归一规则同源）
 * @note ⚠ 必须与 sourceFromJson() 的字段清单**一一对齐**：这里少写一个键，
 *       setVideoSource() 就会把它静默落掉（写盘是整条替换，不是 patch），
 *       下次 load 出来该字段回到默认值——表现是"设置页改过重开就没了"。
 * @note 不做归一：type 的 "mp4→file" 只在读侧做（见 sourceFromJson），所以本函数
 *       会把调用方传进来的原始 type 原样写盘；界面回填时看到的可能是 "mp4"。
 * @note id/url 的 trim 由调用方（setVideoSource）负责，这里不重复处理。
 */

// 取 video.sources 数组（不加锁，供已持锁的成员函数复用）

// 取国标那份流列表，判据与 Gb28181Config::load() 一致：顶层 streams 非空就用它，
// 空了才看 gb28181.streams。两边都数会把同一批流计两遍。


/**
 * @brief 注册表里出现过的 id 列表（数组顺序即界面下拉顺序）
 * @return **可能含重复 id**：手改 JSON 留下同 id 两条时这里就出两条。
 *         去重收口在 setVideoSource()（只认第一条），所以下拉框用本函数拼模型
 *         要自己防重；id 为空的条目被直接跳过，不出现在列表里。
 */
QStringList ConfigManager::videoSourceIds() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    QStringList ids;
    for (const auto &v : sourcesArray(root_)) {
        const QString id = v.toObject()["id"].toString().trimmed();
        if (!id.isEmpty())
            ids.append(id);
    }
    return ids;
}

/**
 * @brief 注册表全部条目（数组顺序即界面下拉顺序）
 * @return **id 为空的条目被直接跳过**，不出现在结果里（也没有"未命名"占位），
 *         所以 out.size() 可能小于 JSON 里 sources 数组的长度；
 *         同 id 的重复条目会**都**返回（去重只在 setVideoSource 写侧做）
 */
QList<VideoSourceCfg> ConfigManager::videoSources() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    QList<VideoSourceCfg> out;
    for (const auto &v : sourcesArray(root_)) {
        const VideoSourceCfg s = sourceFromJson(v.toObject());
        if (!s.id.isEmpty())
            out.append(s);
    }
    return out;
}

VideoSourceCfg ConfigManager::videoSource(const QString &id) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return videoSourceInRoot(root_, id);
}

VideoSourceCfg ConfigManager::videoSourceFromJson(const QJsonObject &o)
{
    return sourceFromJson(o);
}

VideoSourceCfg ConfigManager::videoSourceInRoot(const QJsonObject &root, const QString &id)
{
    if (id.isEmpty())
        return VideoSourceCfg();
    for (const auto &v : sourcesArray(root)) {
        const VideoSourceCfg s = sourceFromJson(v.toObject());
        if (s.id == id)
            return s;
    }
    // 悬空 id 不回退成"随便挑一条"：调用方拿到空 cfg（id 与 url 都空）就该报错或跳过，
    // 与 resolveChannelSource() 那条"悬空不 fallback 内联"的口径同一判据。
    return VideoSourceCfg();
}

bool ConfigManager::setVideoSource(const VideoSourceCfg &source)
{
    const QString id = source.id.trimmed();
    const QString url = source.url.trimmed();
    // 主键或地址为空时不写入，避免产生有 id 无 url 的流：
    // 那种条目被通道引用后解析得出空地址，界面就是无声黑屏，比报错难查。
    if (id.isEmpty() || url.isEmpty())
        return false;

    std::lock_guard<std::mutex> lock(mutex_);
    VideoSourceCfg normalized = source;
    normalized.id = id;
    normalized.url = url;

    QJsonArray arr = sourcesArray(root_);
    QJsonArray kept;
    bool replaced = false;
    for (const auto &v : arr) {
        const QString one = v.toObject()["id"].toString().trimmed();
        if (one == id) {
            // 手改 JSON 很容易留下同 id 两条；只保留第一条的**替换结果**，
            // 否则"命中哪条"取决于数组顺序，同样的配置两个进程跑出两样行为。
            if (!replaced) {
                kept.append(sourceToJson(normalized));
                replaced = true;
            }
            continue;
        }
        kept.append(v);
    }
    if (!replaced)
        kept.append(sourceToJson(normalized));
    writeSourcesArray(root_, kept);
    return true;
}

void ConfigManager::removeVideoSource(const QString &id)
{
    if (id.isEmpty())
        return;
    std::lock_guard<std::mutex> lock(mutex_);

    QJsonArray arr = sourcesArray(root_);
    QJsonArray kept;
    for (const auto &v : arr) {
        if (v.toObject()["id"].toString().trimmed() != id)
            kept.append(v);
    }
    writeSourcesArray(root_, kept);

    // 引用一起清（与 removeModelParam 同一政策）：只删条目就会留下悬空 id，
    // 而悬空 id 的通道是"不打开 + 一条告警"，现场只看画面容易当成摄像头坏了。
    QJsonObject video = root_["video"].toObject();
    QJsonArray channels = video["channels"].toArray();
    for (int i = 0; i < channels.size(); ++i) {
        QJsonObject o = channels[i].toObject();
        if (o["source_id"].toString().trimmed() == id) {
            o["source_id"] = QString();
            channels[i] = o;
        }
    }
    video["channels"] = channels;
    root_["video"] = video;
}

/**
 * @brief 有多少处正在引用这条流（删之前给界面确认用）
 * @param id 流 id；空串直接返回 0（不遍历）
 * @return 引用处数量，两类消费者合并计数：video.channels[].source_id
 *         + 国标流列表里的 source_id
 * @note 国标那半边的取段判据与 Gb28181Config::load() **同一条**（见 gbStreamsArray：
 *       顶层 streams 非空就用它，否则才看 gb28181.streams），两处都数会把同一批流
 *       计两遍，让删除守卫报出"被引用 2 次"这种根本对不上的数。
 * @note 只做字符串相等比较（trim 后），不解析 gb28181 段的 enabled——
 *       一条禁用的国标流仍然算在引用，这是刻意的：它一旦在平台侧被启用就会立刻悬空。
 */
int ConfigManager::videoSourceReferrerCount(const QString &id) const
{
    if (id.isEmpty())
        return 0;
    std::lock_guard<std::mutex> lock(mutex_);
    int n = 0;
    for (const auto &v : root_["video"].toObject()["channels"].toArray()) {
        if (v.toObject()["source_id"].toString().trimmed() == id)
            ++n;
    }
    for (const auto &v : gbStreamsArray(root_)) {
        if (v.toObject()["source_id"].toString().trimmed() == id)
            ++n;
    }
    return n;
}

VideoSourceCfg ConfigManager::resolveChannelSource(int ch) const
{
    // 不加本函数自己的锁：channelCfg()/videoSource() 各自持锁，这里再套一层就是死锁
    // （std::mutex 不可重入，见 ConfigManager.h 顶部"重入死锁"那条教训）。
    const VideoChannelCfg c = channelCfg(ch);

    if (!c.sourceId.isEmpty()) {
        const VideoSourceCfg s = videoSource(c.sourceId);
        if (!s.url.isEmpty())
            return s;
        // 悬空 id 不回退到内联 source：
        // 排查的人会盯着 A 看半天。宁可这一路不开，也要把这条告警留在日志里。
        qWarning() << "[ConfigManager] 通道" << ch << "引用的视频流 id 不在 video.sources 里:"
                   << c.sourceId << "—— 这一路不打开（请在设置页重新选流）";
        return VideoSourceCfg();
    }

    if (!c.source.isEmpty()) {
        // 老口径：内联地址直接当源。**type 故意留空** = 交给解码器按 url 前缀嗅探
        // （/dev/video → 摄像头，其余交给 FFmpeg 探容器），行为与加注册表之前逐字一致。
        VideoSourceCfg s;
        s.url = c.source;
        s.note = c.note;
        return s;
    }
    return VideoSourceCfg();
}

// ==========================================
// 模型参数表（video.models，键 = 模型库目录名）
// ==========================================
// 报警类别是"模型的参数"：同一个模型在任何通道、任何槽位触发同一类别。
// 键为 model/library/ 下的目录名，配置中不保存 .rknn / labels.txt 路径
// 路径字符串——路径/标签/类别名仍以模型库为唯一事实源（ModelRegistry 扫描得到），
// 仓库搬迁、换库、重命名目录都不需要重配这份 JSON。


// alarm_class 兼容两种写法：字符串（逗号分隔，老配置的单值就是一个元素）与 JSON 数组
// （手改配置时更直观）。统一成"去空白、去空项、去重、保序"的列表。

// 把一个参数条目解析成结构体（不加锁，供已持锁的成员函数复用）

// 写一个字段；条目不存在就建（建了即保留，不因字段被清空而消失，
// 使清空备注不影响参数表中的模型条目）

// 数值版：conf_threshold 这类键不能用上面那个只吃 QString 的 patch

// 只删一个键（「跟随全局」= 这个键不存在）。不能拿 removeModelParam 代替：
// 那会连 alarm_class 一起抹掉，并把该 id 从每条通道列表里摘出去。

/**
 * @brief 参数表里出现过的库 id
 * @return 按 key **升序**（QJsonObject 内部就是有序 map，与 JSON 里的书写顺序无关），
 *         所以设置页展示的模型顺序不等于现场添加顺序；video 段或 models 段不存在时返回空
 */
QStringList ConfigManager::modelParamKeys() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return videoModelsObject(root_).keys();
}

VideoModelParam ConfigManager::modelParam(const QString &libId) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return parseModelParam(videoModelsObject(root_), libId);
}

QStringList ConfigManager::modelAlarmClasses(const QString &libId) const
{
    return modelParam(libId).alarmClasses;
}

void ConfigManager::setModelAlarmClasses(const QString &libId, const QStringList &classes)
{
    QStringList clean;
    for (const QString &s : classes) {
        const QString t = s.trimmed();
        if (!t.isEmpty() && !clean.contains(t))
            clean << t;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    // 存成逗号分隔字符串：与老配置的单值写法同键同形，单值就是没有逗号的特例。
    patchModelParamField(root_, libId, QStringLiteral("alarm_class"), clean.join(QLatin1Char(',')));
}

void ConfigManager::setModelLabel(const QString &libId, const QString &label)
{
    std::lock_guard<std::mutex> lock(mutex_);
    patchModelParamField(root_, libId, QStringLiteral("label"), label.trimmed());
}

void ConfigManager::setModelNote(const QString &libId, const QString &note)
{
    std::lock_guard<std::mutex> lock(mutex_);
    patchModelParamField(root_, libId, QStringLiteral("note"), note);
}

float ConfigManager::modelConfThreshold(const QString &libId) const
{
    return modelParam(libId).confThreshold;   // 负数 = 未配置
}

void ConfigManager::setModelConfThreshold(const QString &libId, qreal val)
{
    std::lock_guard<std::mutex> lock(mutex_);
    // 下限 0.05 是安全闸不是审美：量化输出的模型把阈值打到 u8 网格上比较
    // （yolo11_model.hpp 的 process_u8/process_i8），阈值到 0 会让 score_sum 预筛
    // 整体失效、validCount 爆到上限，随后是 O(N²) 的 NMS——推断线程冻死，
    // 画面卡住且没有任何看门狗会拉它起来。
    patchModelParamNumber(root_, libId, QStringLiteral("conf_threshold"),
                          qBound(0.05, val, 1.0));
}

void ConfigManager::clearModelConfThreshold(const QString &libId)
{
    std::lock_guard<std::mutex> lock(mutex_);
    eraseModelParamField(root_, libId, QStringLiteral("conf_threshold"));
}

void ConfigManager::removeModelParam(const QString &libId)
{
    std::lock_guard<std::mutex> lock(mutex_);
    const QString id = libId.trimmed();
    if (id.isEmpty())
        return;

    QJsonObject video = root_["video"].toObject();
    QJsonObject models = video["models"].toObject();
    models.remove(id);
    video["models"] = models;

    // 各通道列表里一并剔除：只删条目不删引用，会留下"通道在用、参数表没有"的悬空槽位
    QJsonArray chans = video["channels"].toArray();
    for (int i = 0; i < chans.size(); ++i) {
        QJsonObject o = chans[i].toObject();
        QJsonArray arr = o["models"].toArray();
        bool hit = false;
        for (int k = arr.size() - 1; k >= 0; --k) {
            if (arr[k].toString() == id) { arr.removeAt(k); hit = true; }
        }
        if (hit) { o["models"] = arr; chans[i] = o; }
    }
    video["channels"] = chans;
    root_["video"] = video;
}

QList<int> ConfigManager::modelParamUsers(const QString &libId) const
{
    // 按「有效模型」计数：流通道看 features→tasks 展开后的模型，内联通道看 channels[].models。
    // 每个通道内部会各自取锁，这里不能再套 mutex_（channelEffectiveModelIds → channelSlotPlan 已锁）。
    QList<int> users;
    for (int ch = 0; ch < channelCount(); ++ch)
        if (channelEffectiveModelIds(ch).contains(libId.trimmed()))
            users.append(ch);
    return users;
}

// ==========================================
// 任务（功能）注册表与 流功能/任务模型 配置
// ==========================================
// 五个内建任务的稳定 id 与中文名。任务 = 「能力 + 它绑定的模型 + 报警类别」，
// 按流配置功能、按任务绑定模型：
// 模型、该功能报什么类别，三件事各归各的键，改起来互不牵连。
// 详见 plan/task-features.md。

const QStringList &ConfigManager::builtinTaskIds()
{
    static const QStringList ids = {
        QStringLiteral("ppe"), QStringLiteral("smoking"), QStringLiteral("fire"),
        QStringLiteral("ladder_guard"), QStringLiteral("fire_guard")};
    return ids;
}

QString ConfigManager::taskDisplayName(const QString &taskId)
{
    if (taskId=="fence_depth") return QStringLiteral("电子围栏 · 深度");
    if (taskId=="fence_person") return QStringLiteral("电子围栏 · 人员检测");
    if (taskId=="count_face_detect") return QStringLiteral("人员清点 · 人脸检测");
    if (taskId=="count_face_match") return QStringLiteral("人员清点 · 人脸比对");
    if (taskId=="count_tools") return QStringLiteral("工具清点");
    if (taskId == QLatin1String("ppe")) return QStringLiteral("安全着装");
    if (taskId == QLatin1String("smoking")) return QStringLiteral("吸烟行为");
    if (taskId == QLatin1String("fire")) return QStringLiteral("明火监测");
    if (taskId == QLatin1String("ladder_guard")) return QStringLiteral("登高看护");
    if (taskId == QLatin1String("fire_guard")) return QStringLiteral("动火看护");
    return taskId;
}

bool ConfigManager::taskHasAlarmClass(const QString &taskId)
{
    return taskId == QLatin1String("ppe")
        || taskId == QLatin1String("smoking")
        || taskId == QLatin1String("fire");
}

bool ConfigManager::taskNeedsPerson(const QString &taskId)
{
    return taskId == QLatin1String("ladder_guard")
        || taskId == QLatin1String("fire_guard");
}

// 任务 → 内置默认模型（只在 tasks 段缺键时兜底，写盘后即显式存在）

// 检测任务的内置默认报警类别（只给有报警类别的任务；两个看护是规则任务，恒空）


QString ConfigManager::taskModel(const QString &taskId) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    const QString m = tasksObject(root_)[taskId].toObject()[QStringLiteral("model")].toString().trimmed();
    return m.isEmpty() ? builtinTaskDefaultModel(taskId) : m;
}

void ConfigManager::setTaskModel(const QString &taskId, const QString &modelId)
{
    if (taskId.trimmed().isEmpty())
        return;
    std::lock_guard<std::mutex> lock(mutex_);
    QJsonObject video = root_[QStringLiteral("video")].toObject();
    QJsonObject tasks = video[QStringLiteral("tasks")].toObject();
    QJsonObject o = tasks[taskId].toObject();
    o[QStringLiteral("model")] = modelId.trimmed();
    tasks[taskId] = o;
    video[QStringLiteral("tasks")] = tasks;
    root_[QStringLiteral("video")] = video;
}

QStringList ConfigManager::taskAlarmClasses(const QString &taskId) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    QStringList classes = parseAlarmClasses(tasksObject(root_)[taskId].toObject()[QStringLiteral("alarm_class")]);
    if (classes.isEmpty() && taskHasAlarmClass(taskId))
        classes = builtinTaskDefaultAlarmClasses(taskId);
    return classes;
}

void ConfigManager::setTaskAlarmClasses(const QString &taskId, const QStringList &classes)
{
    if (taskId.trimmed().isEmpty())
        return;
    QStringList clean;
    for (const QString &s : classes) {
        const QString t = s.trimmed();
        if (!t.isEmpty() && !clean.contains(t))
            clean << t;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    QJsonObject video = root_[QStringLiteral("video")].toObject();
    QJsonObject tasks = video[QStringLiteral("tasks")].toObject();
    QJsonObject o = tasks[taskId].toObject();
    o[QStringLiteral("alarm_class")] = clean.join(QLatin1Char(','));
    tasks[taskId] = o;
    video[QStringLiteral("tasks")] = tasks;
    root_[QStringLiteral("video")] = video;
}

QStringList ConfigManager::streamFeatures(const QString &sourceId) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto &v : sourcesArray(root_)) {
        const VideoSourceCfg s = sourceFromJson(v.toObject());
        if (s.id == sourceId)
            return s.features;
    }
    return {};
}

void ConfigManager::setStreamFeatures(const QString &sourceId, const QStringList &features)
{
    if (sourceId.trimmed().isEmpty())
        return;
    QStringList clean;
    for (const QString &f : features) {
        const QString t = f.trimmed();
        if (!t.isEmpty() && !clean.contains(t))
            clean << t;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    QJsonArray arr = sourcesArray(root_);
    for (int i = 0; i < arr.size(); ++i) {
        QJsonObject o = arr[i].toObject();
        if (o[QStringLiteral("id")].toString().trimmed() != sourceId)
            continue;
        QJsonArray feat;
        for (const QString &f : clean)
            feat.append(f);
        o[QStringLiteral("features")] = feat;
        arr[i] = o;
        break;
    }
    writeSourcesArray(root_, arr);
}

QList<ConfigManager::ChannelSlotPlan> ConfigManager::channelSlotPlan(int ch) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    QList<ChannelSlotPlan> plan;
    const QJsonObject video = root_[QStringLiteral("video")].toObject();
    const QJsonObject chan = channelObjectAt(video, ch);
    const QString sid = chan[QStringLiteral("source_id")].toString().trimmed();

    if (!sid.isEmpty()) {
        // 流功能 → 任务 → 模型：按 features 顺序展开，同模型去重、报警类别取并集。
        QStringList features;
        for (const auto &v : sourcesArray(root_)) {
            if (v.toObject()[QStringLiteral("id")].toString().trimmed() == sid) {
                features = sourceFromJson(v.toObject()).features;
                break;
            }
        }
        const QJsonObject tasks = tasksObject(root_);
        QStringList order;                    // 模型首现顺序（= 槽位顺序）
        QHash<QString, QStringList> alarmByModel;
        for (const QString &f : features) {
            QString m = tasks[f].toObject()[QStringLiteral("model")].toString().trimmed();
            if (m.isEmpty())
                m = builtinTaskDefaultModel(f);
            if (m.isEmpty())
                continue;
            QStringList ac = parseAlarmClasses(tasks[f].toObject()[QStringLiteral("alarm_class")]);
            if (ac.isEmpty() && taskHasAlarmClass(f))
                ac = builtinTaskDefaultAlarmClasses(f);
            if (!order.contains(m))
                order << m;
            for (const QString &c : ac)
                if (!alarmByModel[m].contains(c))
                    alarmByModel[m] << c;
        }
        for (const QString &m : order) {
            ChannelSlotPlan p;
            p.modelId = m;
            p.alarmClasses = alarmByModel.value(m);
            plan.append(p);
        }
        return plan;
    }

    // 内联通道（无 source_id）：按 channels[].models + video.models[].alarm_class 解析
    const QJsonObject models = videoModelsObject(root_);
    for (const auto &v : chan[QStringLiteral("models")].toArray()) {
        const QString m = v.toString().trimmed();
        if (m.isEmpty())
            continue;
        ChannelSlotPlan p;
        p.modelId = m;
        p.alarmClasses = parseModelParam(models, m).alarmClasses;
        plan.append(p);
    }
    return plan;
}

QStringList ConfigManager::channelEffectiveModelIds(int ch) const
{
    QStringList ids;
    for (const ChannelSlotPlan &p : channelSlotPlan(ch))
        ids << p.modelId;
    return ids;
}

// ==========================================
// 检测参数配置
// ==========================================

// ============================================================================
// 获取置信度阈值
// ============================================================================
// 阈值范围 0.0 ~ 1.0，默认 0.25
// 只有置信度高于此阈值的检测结果才会被输出
//
// 调低：检测更多目标，但误检增多
// 调高：检测更少目标，但漏检增多
// ============================================================================
/**
 * @brief 全局置信度阈值，返回**缓存值** confThreshold_
 * @note 实际取值区间是 [0.05, 1.0]，由 setConfThreshold() 与
 *       ModelRegistry::resolveConfThreshold() **两处**夹出来（setter 挡 UI，
 *       resolver 挡"手改 JSON 后直接 load"那条路）。下限 0.05 是安全闸不是审美：
 *       量化模型把阈值打到 u8 网格上比较，0 会让 score_sum 预筛整体失效、
 *       候选爆到上限，接着是 O(N²) NMS，推断线程冻死且没有看门狗。
 * @note 本函数读的是缓存不是 root_：绕过 setter 直接改 detect.conf_threshold，
 *       这里不会变（缓存只在 load() 末尾的 updateCache() 刷一次）。
 * @note 它是回落链的**底座**：真正生效的每模型阈值请读
 *       ModelRegistry::resolveConfThreshold()，别直接拿本函数当"生效值"。
 */
double ConfigManager::confThreshold() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return confThreshold_;  // 返回缓存值，避免每次反序列化 JSON
}

// 设置置信度阈值
void ConfigManager::setConfThreshold(double val)
{
    std::lock_guard<std::mutex> lock(mutex_);
    val = qBound(0.05, val, 1.0);  // 下限 0.05：0 会让量化模型的预筛整体失效（见 setModelConfThreshold）
    QJsonObject detect = root_["detect"].toObject();
    detect["conf_threshold"] = val;
    root_["detect"] = detect;
    confThreshold_ = val;  // 更新缓存
}

// ============================================================================
// 获取 NMS（非极大值抑制）阈值
// ============================================================================
// 阈值范围 0.0 ~ 1.0，默认 0.45
// 用于消除重叠的检测框
//
// NMS 过程：
//   1. 按置信度排序所有检测框
//   2. 选择置信度最高的框
//   3. 删除与其 IoU（交并比）大于阈值的其他框
//   4. 重复直到所有框都被处理
//
// 调低：更激进地合并重叠框
// 调高：保留更多重叠框
// ============================================================================
/**
 * @brief 全局 NMS 阈值，返回缓存值 nmsThreshold_；**只有全局一档**，无每模型覆盖
 * @note 不设下限（setter 只夹 [0.0,1.0]）：调低是"合并得更狠"，方向上是变少不是变多，
 *       不存在置信度那条"预筛失效→候选爆炸"的失败模式，所以故意不给它编一个假护栏。
 *       不加每模型覆盖同理：NMS 是 IoU 合并口径，跨模型基本一致。
 * @note 与 confThreshold() 一样读缓存，缓存只在 load() 末尾刷一次。
 */
double ConfigManager::nmsThreshold() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return nmsThreshold_;  // 返回缓存值
}

// 设置 NMS 阈值
void ConfigManager::setNmsThreshold(double val)
{
    std::lock_guard<std::mutex> lock(mutex_);
    val = qBound(0.0, val, 1.0);  // 限制范围 0.0 ~ 1.0
    QJsonObject detect = root_["detect"].toObject();
    detect["nms_threshold"] = val;
    root_["detect"] = detect;
    nmsThreshold_ = val;  // 更新缓存
}

// ============================================================================
// 电子围栏配置
// ============================================================================
// config.json 中的 geofence 段格式：
// {
//   "geofence": {
//     "enabled": true,                    // 是否启用围栏检测
//     "mode": "inside_alarm",             // 【退役键】报警规则改由每个形状的 role 决定。
//                                         // 运行期无人读它；只在 FenceManager::loadFromConfig
//                                         // 为缺少 role 的形状补一次角色。
//     "channels": {                       // 各通道围栏配置
//       "0": {                            // 通道 0（通道 1）
//         "shapes": [                     // 围栏形状列表
//           {
//             "type": "rectangle",        // 形状类型："rectangle"/"polygon"
//             "role": "forbidden",        // 角色："forbidden"=禁区（进去就报）
//                                         //       "workzone"=岗区域（在外面就报）
//                                         // 缺键→按上面的 mode 推断；认不出→forbidden
//             "points": [[100,50],[300,200]]  // 顶点坐标（归一化内容坐标 0..10000）
//           }
//         ]
//       }
//     },
//     "alarmClass": "person",             // 触发围栏报警的检测类别（单值；围栏不属于
//                                         // 级联模型，判定只看"这一路里是不是人"）
//     "throttleSeconds": 10               // 围栏报警节流下限：每通道每【角色】每类别窗口内只出一条。
//                                         // "一个人站进去只报一次"是解码器的进入沿事件表决定的，
//                                         // 这个窗口只兜住沿抖动/遮挡重匹配/多人同时违规。
//                                         // 分角色是必须的：否则闯入后 10 秒内的离岗会被吞掉
//   }
// }
//
// 坐标系说明：
//   - channels.<ch>.coord 标记形状顶点的坐标空间："norm"=归一化视频内容坐标
//     （0..10000，横轴除帧宽、纵轴除帧高），本版本读写只用这一种；
//     缺键或 "pixel" 是归一化之前的 widget 像素数据，由 FenceManager::loadFromConfig
//     就地换算并改写标记（换算口径见该函数注释）。
//   - 判定端不需要 widget 几何，overlay_w/h 已退役，只在换算那一次被当分母读。
// ============================================================================

/**
 * @brief 检查电子围栏是否启用
 * @return: true=启用，false=禁用（默认 false）
 */
