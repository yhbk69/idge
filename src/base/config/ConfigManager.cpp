/**
 * @file ConfigManager.cpp
 * @brief 配置加载、schema 迁移与保存。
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
#include <QFileInfo>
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

// ============================================================================
// 获取单例实例
// ============================================================================
// 使用静态局部变量保证线程安全的懒汉式单例
// C++11 标准保证静态局部变量的初始化是线程安全的
// ============================================================================
ConfigManager &ConfigManager::instance()
{
    static ConfigManager mgr;
    return mgr;
}

// ============================================================================
// 从 JSON 文件加载配置
// ============================================================================
// 如果文件不存在，自动创建默认配置并保存。
// 默认配置（schema V2）：
//   - 模型参数表：ppe 报 un_helmet（按模型库目录名索引，配置里没有路径）
//   - 4 路视频都指向 "assets/test/192.mp4"，每路挂 ppe
//   - 围栏：启用、inside_alarm、类别 person、节流 10 秒
//   - 置信度阈值 0.25 / NMS 0.45
//   - recording.enabled=true（报警必带关联片段）、alarm_uplink.enabled=false（默认不往外发）
//
// 参数：
//   - path: 配置文件路径（默认 data/config.json）
//
// ============================================================================


/**
 * @brief 载入整份 config.json 到 root_，并按需跑一次性迁移
 * @param path 路径；相对路径按**当前工作目录**解析（RuntimePaths::configFile() 就是相对
 *             路径，所以经 run.sh 起时会读到构建目录那份，见 runtime_paths.h 文件头）
 * @note 全程持 mutex_，因此本函数内的所有迁移分支**不得**回调任何会回头取本类锁的对象
 *       （ModelRegistry::resolveChannelSlots()/referenceCount() 首当其冲）——
 *       std::mutex 不可重入，那就是启动死锁。ConfigManager.h 顶部第 2 条是同一条教训。
 * @note ⚠ 三条失败路径的结果**并不都是"空配置"**，别按"load 失败就是默认值"理解：
 *       - 文件不存在：写入整套 schema V2 默认并 saveUnsafe() 落盘后**直接 return**
 *         （连 updateCache() 都不走，缓存值仍是构造期的 0.25/0.45/true/30——
 *          恰好与刚写进去的默认值相同，所以现状无害，但改默认值时这几格要一起改）；
 *       - JSON 语法错/文件损坏：root_ 被置空 → 全部 getter 走内置兜底，
 *         原文件内容被静默丢弃（下一次 save() 会把兜底结果覆盖回去）；
 *       - 打不开（权限/只读挂载）：只 qWarning，**root_ 保持上一次 load 的内容不变**——
 *         进程内重复调用 load() 时这一条会让人误以为"配置回滚了"。
 * @postcondition root_ 至多多出被补齐的那几段；迁移有改动就立即落盘（幂等：
 *                第二次启动 hasSchemaV2() 为真，整段迁移被跳过）。
 */
void ConfigManager::load(const QString &path)
{
    std::lock_guard<std::mutex> lock(mutex_);
    configPath_ = path;
    QFile file(path);

    // 文件不存在时，创建默认配置
    if (!file.exists()) {
        // 视频配置（schema V2）：模型参数表 + 四路各自有序模型列表
        root_["video"] = makeVideoDefaults();

        // 检测参数配置
        // 只写有 getter 的键。
        root_["detect"] = QJsonObject{
            {"conf_threshold", 0.25},  // 置信度阈值
            {"nms_threshold", 0.45}   // NMS 阈值
        };

        // 报警视频录制（硬件编码环形缓冲区）
        root_["recording"] = makeRecordingDefaults();

        // 报警上行（P0-1：报警信息 + 截图 + 片段经 WS 推送）
        root_["alarm_uplink"] = makeAlarmUplinkDefaults();

        // Pad 接口 v1 的服务端（本机是服务端，Pad 连进来）。同样出厂关：开一个明文零鉴权
        // 的监听口必须人来决定。
        root_["pad_server"] = makePadServerDefaults();

        // 报警等级：按报警类型（alarmType）配置等级（1紧急 2重要 3一般 4提示）。
        // 等级由服务端下发。
        root_["alarm"] = makeAlarmDefaults();

        // 电子围栏整段：此前默认分支根本不写 geofence，getter 又兜底 false，
        // 新装现场"画了围栏也不报警"只能靠 FenceManager 的有形状强制启用兜底
        // （审计 P1-14）。整段落进文件，开关可见可改，与出厂模板口径一致。
        root_["geofence"] = makeGeofenceDefaults();

        // 智能识别/扫码：用哪个节点 + 采多大分辨率。两个键都有 getter，所以写出来；
        // 此前这段根本不进默认配置，"用哪只摄像头、多少像素"全靠运行时猜、现场无法改。
        // camera 留空 = 走 probeCameraNode() 实探测；camera_size 是帧率与清晰度的旋钮。
        root_["smartRecognition"] = QJsonObject{
            {"camera", QString()},
            {"camera_size", QString::fromLatin1(kDefaultCameraSize)},
        };

        saveUnsafe();  // 保存默认配置
        return;
    }

    // 读取并解析 JSON 文件
    // 解析失败/文件损坏时不抛异常：先把**原文**备份到 <config>.corrupt-<时间戳>
    // 再把 root_ 置空走内置兜底，原文备份保留现场配置。
    // 程序仍可带默认配置启动，运维手里还留着坏原文可以人肉捞字段。
    if (file.open(QIODevice::ReadOnly)) {
        const QByteArray raw = file.readAll();
        QJsonDocument doc = QJsonDocument::fromJson(raw);
        if (doc.isNull()) {
            qWarning() << "[ConfigManager] JSON 解析失败:" << path;
            if (!raw.trimmed().isEmpty()) {
                const QString backup = path + QStringLiteral(".corrupt-")
                    + QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-hhmmss"));
                QFile bf(backup);
                if (bf.open(QIODevice::WriteOnly)) {
                    bf.write(raw);
                    bf.close();
                    qWarning() << "[ConfigManager] 损坏原文已备份到:" << backup;
                } else {
                    qWarning() << "[ConfigManager] 损坏原文备份失败（内容将只存在于内存兜底）:"
                               << bf.errorString();
                }
            }
            root_ = QJsonObject();
        } else {
            root_ = doc.object();
        }
        file.close();
    } else {
        qWarning() << "[ConfigManager] 文件打开失败:" << path;
    }

    // ===== 一次性迁移（仅旧 schema 才走）=====
    // 顺序有讲究：migrateModelPaths 先把绝对路径/平铺路径归一到 model/library/<id>/model.rknn，
    // migrateSchemaV2 才能用纯字符串把库目录名提出来当模型键。
    // V2 文件不含 model/cascade 两段，路径迁移仅对 V1 执行。
    if (!hasSchemaV2(root_)) {
        bool changed = false;
        if (migrateModelPaths()) {
            qInfo() << "[ConfigManager] 已将旧模型路径归一到模型库规范 (model/library/)";
            changed = true;
        }
        if (migrateSchemaV2()) {
            qInfo() << "[ConfigManager] 已迁移到 schema V2：模型按通道配、报警类归到模型参数 (video.models/channels)";
            changed = true;
        }
        if (changed)
            saveUnsafe();
    }

    // 缺 recording 段时补齐默认值（enabled=true，报警片段是需求验收项），让开关在文件里可见
    if (migrateRecordingDefaults()) {
        qInfo() << "[ConfigManager] 已补齐报警视频录制默认配置 (recording/)";
        saveUnsafe();
    }

    // 缺 geofence 段时补齐默认值（enabled=true，与出厂模板同口径）。
    // 段落了文件后，"显式 false 关不掉围栏"的老问题才有明确的判据（审计 P2-3）。
    if (migrateGeofenceDefaults()) {
        qInfo() << "[ConfigManager] 已补齐电子围栏默认配置 (geofence/)";
        saveUnsafe();
    }

    // 缺 alarm_uplink 段时补齐默认值（enabled=false，默认不往外发；见 migrate 注释）
    if (migrateAlarmUplinkDefaults()) {
        qInfo() << "[ConfigManager] 已补齐报警上行默认配置 (alarm_uplink/)";
        saveUnsafe();
    }

    // 缺 pad_server 段时补齐默认值（enabled=true：这台设备的用途就是被 Pad 连）
    if (migratePadServerDefaults()) {
        qInfo() << "[ConfigManager] 已补齐 Pad 服务端默认配置 (pad_server/)";
        saveUnsafe();
    }

    // 缺 pad_http 段时补齐默认值。⚠ 默认 enabled=true，所以这一句补齐本身就意味着
    // 老配置在本次启动之后开始监听 8899（写面）——与 pad_server 那句"出厂默认开"同一个决定。
    if (migratePadHttpDefaults()) {
        qInfo() << "[ConfigManager] 已补齐 Pad HTTP 面默认配置 (pad_http/)，默认监听 8899";
        saveUnsafe();
    }

    // 缺 pad_rtsp 段时补齐默认值（enabled=true, port=8554）：补齐后 §6.1 的 liveUrl
    // 会改指本机带框 RTSP 直播源，而不是原始摄像头地址。
    if (migratePadRtspDefaults()) {
        qInfo() << "[ConfigManager] 已补齐 Pad RTSP 直播默认配置 (pad_rtsp/)，默认监听 8554";
        saveUnsafe();
    }

    // 缺 alarm 段时补齐默认等级：detection=3、fence_in/out=1。
    // 等级从服务端下发，缺段/缺类型都兜底到 3，保证所有报警都有等级。
    if (migrateAlarmDefaults()) {
        qInfo() << "[ConfigManager] 已补齐报警等级默认配置 (alarm.levels)";
        saveUnsafe();
    }

    // 缺 video.sources 段时补一个空数组（不改各通道已有的内联 source）
    if (migrateVideoSourcesDefaults()) {
        qInfo() << "[ConfigManager] 已补齐视频流注册表空段 (video.sources)";
        saveUnsafe();
    }

    // 老配置没有 video.tasks / sources[].features 时迁移到「任务模型」schema：
    // 能力按流开启、每个任务绑定自己的模型与报警类别。幂等：迁移后 tasks 段存在即跳过。
    if (migrateTaskSchema()) {
        qInfo() << "[ConfigManager] 已迁移到任务模型 schema：按流开启功能、按任务配模型 (video.tasks/sources[].features)";
        saveUnsafe();
    }

    // 从 root_ 更新缓存值（避免每次 getter 都反序列化 JSON）
    updateCache();
}

// ============================================================================
// 模型路径一次性迁移（load 内持锁调用，仅 schema V1 文件）
// ============================================================================
// 只做一件事：把旧写法归一成 model/library/<id>/model.rknn，好让紧跟其后的
// migrateSchemaV2() 用纯字符串提出库目录名当模型键。规则（详见
// plan/model_management.md §一"路径迁移规则"）：
//   1) 绝对路径去前缀：/任意前缀/model/xxx → model/xxx，仓库整体搬迁后配置不失效
// V2 文件里没有 model/cascade 两段，本函数不再被调用（配置里根本不存路径）。
// 返回是否发生了修改；调用方据此决定是否 saveUnsafe() 落盘。
// 注：coco 权重已从 model/library 删除，旧平铺路径不再映射到库内文件，
// 因此这里只保留"绝对路径去前缀"，避免把老配置指向已不存在的目录。
// ============================================================================

/**
 * @brief 把 root_ 里 V1 的模型路径就地归一（只在 !hasSchemaV2() 时被 load() 调用）
 * @return true=root_ 里至少有一个路径串被改写过（调用方据此决定是否 saveUnsafe()）
 * @note 前置：调用方必须已持有 mutex_。
 * @note TODO: 本函数是"读改写整个 cascade 段"，所以**即使 root_ 里原本没有 cascade**
 *       也会被写回一个 {"models": []} 空对象（末尾那两行是无条件赋值的）。
 *       现网触发条件很窄：只有 JSON 解析失败使 root_ 变空、或 V1 之前那种怪文件，
 *       且 changed=false 时不落盘，所以只在"有人随后调 save()"时把空段写进文件。
 */
bool ConfigManager::migrateModelPaths()
{
    bool changed = false;
    auto fix = [&changed](const QString &v) {
        const QString n = migrateOneModelPath(v);
        if (n != v)
            changed = true;
        return n;
    };

    // 全局 model.path / model.label
    QJsonObject model = root_["model"].toObject();
    if (!model.isEmpty()) {
        if (model.contains("path")) model["path"] = fix(model["path"].toString());
        if (model.contains("label")) model["label"] = fix(model["label"].toString());
        root_["model"] = model;
    }

    // cascade.models[] 每槽 path / label
    QJsonObject cascade = root_["cascade"].toObject();
    QJsonArray arr = cascade["models"].toArray();
    for (int i = 0; i < arr.size(); ++i) {
        QJsonObject o = arr[i].toObject();
        const QString p = o["path"].toString();
        const QString l = o["label"].toString();
        const QString np = fix(p);
        const QString nl = fix(l);
        if (np != p) o["path"] = np;
        if (nl != l) o["label"] = nl;
        arr[i] = o;
    }
    cascade["models"] = arr;
    root_["cascade"] = cascade;

    return changed;
}

// ============================================================================
// schema V1 → V2 一次性迁移（load 内持锁调用）
// ============================================================================
// V1：全局一份 5 个级联槽（槽 1 的模型取 model.path、槽 2~5 取 cascade.models[i].path，
//     而报警类/标签/备注一律取 cascade.models[i]），四路视频共用同一套。
// V2：video.models  = 按"模型库目录名"索引的参数表（报警类别是模型的参数）
//     video.channels = 4 项数组，下标即通道号，各带自己的有序模型列表
//
// 迁移把"哪些模型在用"折成参数表条目、把"哪一路在用"写成通道列表。
// V1 本来就是四路共用一套，所以把同一份模型列表广播到每个通道，行为完全等价。
//
// ⚠ 本函数在 load() 持锁上下文里跑，绝不能回调 ModelRegistry：它的
//   referenceCount()/resolveChannelSlots() 会回头取 ConfigManager 的锁，
//   std::mutex 不可重入 → 启动死锁。所以路径→库 id 只做纯字符串换算。
// ============================================================================

// "…/model/library/<id>/model.rknn" → "<id>"；不是这个规范写法返回空串
// （平铺的 model/yolo11n.rknn、自定义目录都拿不到 id，只能让人在模型管理页导入后重配）

// 某个库模型的 labels.txt 里有没有这个类别名（迁移时用来挑围栏类别）
// 直接读文件而不走 ModelRegistry，原因同上（避免回头取锁）

/**
 * @brief root_ 是否已是 V2 schema
 * @return 判据是 video.channels 这一个键存在（不是"键非空数组"）
 * @note 用作一次性闸门：migrateSchemaV2() 迁移完会把 V1 的 model/cascade/alarm/
 *       video.channelN/video.notes 全删掉，所以这里一旦为真就永久为真，
 *       第二次启动直接跳过整段迁移（可用 md5sum 对比两次启动后的文件验证幂等）。
 *       ⚠ 手工把 "channels": [] 删空但留着键，也会被这里判成"已迁移"——
 *       该键用于判断是否跳过迁移。
 */
bool ConfigManager::hasSchemaV2(const QJsonObject &root)
{
    return root["video"].toObject().contains(QStringLiteral("channels"));
}

// alarm_class 列表解析（定义在模型参数段，迁移与解析共用）

bool ConfigManager::migrateSchemaV2()
{
    if (hasSchemaV2(root_))
        return false;

    QJsonObject video = root_["video"].toObject();
    const QJsonArray cascadeArr = root_["cascade"].toObject()["models"].toArray();
    const QString primaryPath = root_["model"].toObject()["path"].toString();

    // ---- 1. 非空槽 → 参数表条目（同库多槽合并）----
    QStringList orderedIds;  // 按槽序去重后的库 id，就是要广播给每个通道的模型列表
    QJsonObject params;
    for (int i = 0; i < cascadeArr.size(); ++i) {
        const QJsonObject slot = cascadeArr[i].toObject();
        const QString path = (i == 0 && !primaryPath.trimmed().isEmpty())
                                 ? primaryPath          // V1 有效语义：槽 1 取全局 model.path
                                 : slot["path"].toString();
        if (path.trimmed().isEmpty())
            continue;  // 空槽 = 不启用

        const QString libId = pathToLibraryId(path);
        if (libId.isEmpty()) {
            qWarning() << "[ConfigManager] 该模型不在库规范目录 (model/library/<id>/model.rknn) 内,"
                          " 迁移后无法按通道引用，请在『模型管理』页导入后再配:" << path;
            continue;
        }

        QJsonObject o = params[libId].toObject();
        const QString alarmClass = slot["alarm_class"].toString().trimmed();
        if (!alarmClass.isEmpty()) {
            // 同一个库模型出现在多个槽位：报警类是模型属性，把各槽位配过的类别并成一份
            // 多个槽位配过的类别合并为去重列表。
            QStringList merged = parseAlarmClasses(o[QStringLiteral("alarm_class")]);
            if (!merged.contains(alarmClass))
                merged << alarmClass;
            o["alarm_class"] = merged.join(QLatin1Char(','));
        }

        const QString label = slot["label"].toString().trimmed();
        const QString libLabel = QStringLiteral("model/library/%1/labels.txt").arg(libId);
        if (!label.isEmpty() && label != libLabel)
            o["label"] = label;  // 只有指向别处的标签才留覆盖，库内默认标签不写进配置

        const QString note = slot["note"].toString();
        if (o["note"].toString().isEmpty() && !note.isEmpty())
            o["note"] = note;

        if (!orderedIds.contains(libId))
            orderedIds.append(libId);
        params[libId] = o;
    }
    // 条目补齐：alarm_class/note 恒有键（空串也要写出来），现场才知道这是"配过的不报警"
    // 而不是"漏配"；label 只在覆盖时才出现。
    // ⚠ conf_threshold 反过来——**缺键本身就是"跟随全局 detect.conf_threshold"的载体**，
    //    缺键时不补齐，保持该模型跟随全局阈值。
    for (const QString &id : orderedIds) {
        QJsonObject o = params[id].toObject();
        if (!o.contains("alarm_class")) o["alarm_class"] = QString();
        if (!o.contains("note")) o["note"] = QString();
        params[id] = o;
    }

    // ---- 2. video.channel1..4 + notes[] → channels[]（四路广播同一份模型列表）----
    const QJsonArray notes = video["notes"].toArray();
    QJsonArray channels;
    for (int ch = 0; ch < channelCount(); ++ch) {  // channelCount() 是常量内联，持锁调用安全
        QJsonArray models;
        for (const QString &id : orderedIds) models.append(id);
        channels.append(QJsonObject{
            {"channel", ch},
            {"source", video[QStringLiteral("channel%1").arg(ch + 1)].toString()},
            {"note", ch < notes.size() ? notes[ch].toString() : QString()},
            {"enabled", true},
            {"models", models},
        });
    }

    video["models"] = params;
    video["channels"] = channels;
    video.remove(QStringLiteral("notes"));
    for (int ch = 1; ch <= channelCount(); ++ch)
        video.remove(QStringLiteral("channel%1").arg(ch));
    root_["video"] = video;

    // ---- 3. geofence.alarmClasses[] → alarmClass 单值 ----
    // V1 那个列表是"哪些类名允许进围栏判定"的白名单，V2 里围栏只认一类目标，
    // 所以取"本配置里真有模型能产出它"的第一项：现场 ["person","people"] 且挂了
    // PPE → person；挑不到时回落 person。
    QJsonObject gf = root_["geofence"].toObject();
    if (!gf.isEmpty()) {
        const QJsonArray list = gf["alarmClasses"].toArray();
        QString pick;      // 第一个"本配置的模型真能产出"的类名
        QString fallback;  // 第一个非空类名，作为无候选时的兜底
        for (const auto &v : list) {
            const QString cls = v.toString().trimmed();
            if (cls.isEmpty())
                continue;
            if (fallback.isEmpty())
                fallback = cls;
            for (const QString &id : orderedIds) {
                if (libraryHasClass(id, cls)) { pick = cls; break; }
            }
            if (!pick.isEmpty())
                break;
        }
        if (pick.isEmpty())
            pick = fallback.isEmpty() ? QStringLiteral("person") : fallback;
        gf["alarmClass"] = pick;
        gf.remove(QStringLiteral("alarmClasses"));
        if (!gf.contains(QStringLiteral("throttleSeconds")))
            gf["throttleSeconds"] = 10;  // 围栏报警从此有自己的节流下限（V1 是每帧一条）
        root_["geofence"] = gf;
    }

    // ---- 4. 删除不再使用的 V1 键 ----
    root_.remove(QStringLiteral("cascade"));
    root_.remove(QStringLiteral("model"));
    root_.remove(QStringLiteral("alarm"));

    qInfo() << "[ConfigManager] 迁移结果 模型参数表:" << orderedIds;
    for (int ch = 0; ch < channels.size(); ++ch) {
        const QJsonObject o = channels[ch].toObject();
        qInfo() << "[ConfigManager]   通道" << ch << "源=" << o["source"].toString()
                << "模型=" << o["models"].toArray() << "围栏类别="
                << root_["geofence"].toObject()["alarmClass"].toString();
    }
    return true;
}

// ============================================================================
// 报警视频录制 / 报警上行 默认值一次性迁移（load 内持锁调用）
// ============================================================================
// 老配置里没有这些段时补上全默认值。
// 目的不是给程序兜底（getter 本来就有默认值），而是让这一段落进文件，
// 现场运维能直接看到并改开关，否则要凭空手写一段 JSON。
// 已有段一律不动：现场改过的值不能被启动流程覆盖。
// ============================================================================

bool ConfigManager::migrateRecordingDefaults()
{
    if (root_.contains("recording")) {
        return false;
    }
    root_["recording"] = makeRecordingDefaults();
    return true;
}

// ============================================================================
// 电子围栏默认段
// ============================================================================
// enabled 在这里给 true：与出厂模板 config_example.json 同一口径。
// "新装现场靠 getter 兜底 false，围栏画了也不报"的坑（审计 P1-14）就出在
// 模板说开、代码说关，两边各信各的。形状不落这里（迁 DB 后 config 只留全局参数）。
// ============================================================================

bool ConfigManager::migrateGeofenceDefaults()
{
    if (root_.contains("geofence")) {
        return false;
    }
    root_["geofence"] = makeGeofenceDefaults();
    return true;
}

// enabled 默认 false 的理由和 recording 相反：这是**往外发数据**，
// 且当前链路是明文 ws + 零鉴权，
// 装完就自动往配置里的地址推报警，等于默认把数据送上网，必须人来打开。

bool ConfigManager::migrateAlarmUplinkDefaults()
{
    if (root_.contains("alarm_uplink")) {
        return false;
    }
    root_["alarm_uplink"] = makeAlarmUplinkDefaults();
    return true;
}

// Pad 接口 v1 的服务端（docs/protocol/edge-pad-v1.md §2–§3）。enabled **默认 true**（2026-11-04 现场定：
// 这台设备的用途就是被 Pad 连，出厂就该能连），所以缺键的老配置也会直接开始监听。
// 代价说清楚：这是一个明文零鉴权的入站口，局域网里任何设备都能连进来收报警、拿证据地址；
// 唯一的门是握手时的 Origin 白名单（见 pad_ws_server.cpp 的 originAllowed），
// 不想要就显式写 `"enabled": false`。

bool ConfigManager::migratePadServerDefaults()
{
    if (root_.contains("pad_server")) {
        return false;
    }
    root_["pad_server"] = makePadServerDefaults();
    return true;
}

// Pad 接口 v1 的 HTTP `/api/` 面（docs/protocol/edge-pad-v1.md §4~§7、§9）。
// enabled 默认 **true** 与 pad_server 同一条判断：这台设备的用途就是被 Pad 连。
// 代价必须说清：这是**写**面——局域网内任何设备都能改报警状态（处置/误报/已读）
// 与围栏（建/改/下发/停用）。规约 §2.3 认了"默认不做 Token 鉴权"，本机照做，
// 但不想要就显式写 `"enabled": false`（关掉是不 bind，不是 bind 了再拒）。

bool ConfigManager::migratePadHttpDefaults()
{
    if (root_.contains("pad_http")) {
        return false;
    }
    root_["pad_http"] = makePadHttpDefaults();
    return true;
}

// pad_rtsp 段：把"已画检测框"的画面作为 RTSP 直播流对外发布（Pad 看带框画面）。
// 默认 enabled=true：与 pad_server/pad_http 同一天定案的口径——这台设备的用途就是被 Pad 连。
// 端口 8554：RTSP 默认 554 要 root（uid 1000 + ip_unprivileged_port_start=1024 bind 不上），
// 取一个不与 8090(媒体文件)/8899(http api)/8900(ws) 冲突的非特权口。

bool ConfigManager::migratePadRtspDefaults()
{
    if (root_.contains("pad_rtsp")) {
        return false;
    }
    root_["pad_rtsp"] = makePadRtspDefaults();
    return true;
}

// alarm 段：报警等级按类型配置。键 = alarmType（"detection" / "fence_in" / "fence_out" …），
// 值 = 1~4（1紧急 2重要 3一般 4提示）。等级由服务端下发，getter 对未配置的类型兜底到 3，
// 保证"所有报警都有等级"。

bool ConfigManager::migrateAlarmDefaults()
{
    const QJsonObject defaults = makeAlarmDefaults();
    if (!root_.contains("alarm")) {
        root_["alarm"] = defaults;
        return true;
    }
    // 已有 alarm 段只补**新增类型**的等级键：现场改过的值一律不动，
    // 否则老配置永远拿不到 ladder_no_spotter 的默认等级（getter 会兜底成 3）。
    QJsonObject alarm = root_["alarm"].toObject();
    QJsonObject levels = alarm["levels"].toObject();
    const QJsonObject defLevels = defaults["levels"].toObject();
    bool changed = false;
    for (auto it = defLevels.begin(); it != defLevels.end(); ++it) {
        if (!levels.contains(it.key())) {
            levels[it.key()] = it.value();
            changed = true;
        }
    }
    if (changed) {
        alarm["levels"] = levels;
        root_["alarm"] = alarm;
    }
    // track 段整段补缺（同 migrateVideoSourcesDefaults 的"看得见能写"原则）：
    // 老文件没有这一段，getter 兜底也能跑，但写出来运维才知道有这三个旋钮。
    if (!alarm.contains("track")) {
        alarm["track"] = defaults["track"].toObject();
        root_["alarm"] = alarm;
        changed = true;
    }
    return changed;
}

bool ConfigManager::migrateVideoSourcesDefaults()
{
    if (!root_.contains("video")) {
        return false;   // 连 video 段都没有（V1 之前的怪文件），不归这里管
    }
    QJsonObject video = root_["video"].toObject();
    if (video.contains("sources")) {
        return false;   // 已有段一律不动：现场改过的流不能被启动流程覆盖
    }
    // 只补一个**空数组**，不猜内容：现场的四路此刻还是内联 source，解析走兜底，
    // 补出来的空表既不改行为，也让运维看得见"这里能写流"。
    video["sources"] = QJsonArray();
    root_["video"] = video;
    return true;
}

// ============================================================================
// migrateTaskSchema: 旧「通道挂模型」→ 新「按流开功能 + 按任务配模型」
// ============================================================================
// 触发条件：video.tasks 段不存在（幂等闸门）。只做纯字符串换算，不回调 ModelRegistry。
// 模型 id → 任务 的归属按目录名猜（库里就是 yolo11n-ppe/cigarette/ladder/fire 这几个），
// 猜不到（自定义模型）就留在库里不进任何任务，现场在新界面上手选一次即可。
// 关键点：fire 模型（yolo11n-fire）会同时归到 fire（明火监测）与 fire_guard（动火看护）
// 两个任务——这正是「明火监测 vs 动火看护」边界：同一个火模型，前者报 detection(fire/smoke)，
// 后者只作 fire_no_watcher 的触发源。


bool ConfigManager::migrateTaskSchema()
{
    QJsonObject video = root_["video"].toObject();
    if (video.contains("tasks"))
        return false;   // 已迁移，幂等

    const QJsonObject models = video["models"].toObject();

    // ① 从 video.models 里按模型 id 建 tasks（alarm_class 从模型参数搬到任务）
    QJsonObject tasks;
    for (const QString &id : models.keys()) {
        const QStringList alarm = parseAlarmClasses(models[id].toObject()[QStringLiteral("alarm_class")]);
        for (const QString &task : modelToTaskIds(id)) {
            QJsonObject o = tasks[task].toObject();
            o["model"] = id;
            // 明火监测(fire)承接火模型的报警类别；动火看护(fire_guard)恒空
            if (ConfigManager::taskHasAlarmClass(task) && !alarm.isEmpty())
                o["alarm_class"] = alarm.join(QLatin1Char(','));
            tasks[task] = o;
        }
    }
    // 没被任何旧模型覆盖的任务补内置默认，保证 5 个任务都可见可改
    for (const QString &task : builtinTaskIds()) {
        if (!tasks.contains(task)) {
            QJsonObject o;
            o["model"] = builtinTaskDefaultModel(task);
            tasks[task] = o;
        }
    }

    // ② 每条流：把引用它的通道所用模型归并成该流的 features
    QJsonArray sources = video["sources"].toArray();
    QJsonArray channels = video["channels"].toArray();
    for (int i = 0; i < sources.size(); ++i) {
        QJsonObject s = sources[i].toObject();
        const QString sid = s["id"].toString().trimmed();
        if (sid.isEmpty())
            continue;
        QStringList features;
        for (int k = 0; k < channels.size(); ++k) {
            const QJsonObject c = channels[k].toObject();
            if (c["source_id"].toString().trimmed() != sid)
                continue;
            for (const auto &mv : c["models"].toArray()) {
                const QString m = mv.toString().trimmed();
                if (m.isEmpty())
                    continue;
                for (const QString &task : modelToTaskIds(m))
                    if (!features.contains(task))
                        features << task;
            }
        }
        QJsonArray feat;
        for (const QString &f : features)
            feat.append(f);
        s["features"] = feat;
        sources[i] = s;
    }

    // ③ 流通道的 models 清掉（能力改由流的 features 决定）；内联通道保留 models
    for (int k = 0; k < channels.size(); ++k) {
        QJsonObject c = channels[k].toObject();
        if (!c["source_id"].toString().trimmed().isEmpty())
            c["models"] = QJsonArray();
        channels[k] = c;
    }

    video["tasks"] = tasks;
    video["sources"] = sources;
    video["channels"] = channels;
    root_["video"] = video;
    return true;
}

// ============================================================================
// 从 root_ 更新缓存值
// ============================================================================
// 将高频访问的配置值缓存到成员变量，getter 直接返回缓存值
// 避免每次调用 getter 都做 root_["xxx"].toObject()["yyy"] 的临时对象创建
// ============================================================================
/**
 * @brief 把 4 个高频值从 root_ 刷进成员缓存
 * @note ⚠ 唯一调用点是 load() 的末尾。也就是说缓存只在"载入"这一刻与 root_ 对齐一次，
 *       此后 root_ 与 confThreshold_/nmsThreshold_/storeDetections_/
 *       detectionRetentionDays_ 的一致性**全靠那四个 setter 同时写两边**。
 *       绕过 setter 直接改 root_（例如新增迁移分支里写 detect.conf_threshold）
 *       缓存只覆盖这 4 个高频键，其余 getter 一律现读 root_。
 * @note 缺键时的兜底值写死在这里（0.25/0.45/true/30），与 ConfigManager.h 里那四个
 *       缓存成员的类内默认值必须同数（0.25/0.45/true/30）；否则"从没 load 过"与
 *       "load 了但缺键"两种情况会给出不同的数，而这两种在测试里都会出现。
 *       detect 段的出厂值另在 load() 的文件不存在分支里写一遍，改默认时三处一起看。
 */
void ConfigManager::updateCache()
{
    QJsonObject detect = root_["detect"].toObject();
    confThreshold_ = detect["conf_threshold"].toDouble(0.25);
    nmsThreshold_ = detect["nms_threshold"].toDouble(0.45);

    QJsonObject db = root_["database"].toObject();
    storeDetections_ = db["storeDetections"].toBool(true);
    detectionRetentionDays_ = db["detectionRetentionDays"].toInt(30);
}

// ============================================================================
// 将当前配置保存到 JSON 文件（内部不加锁版本）
// ============================================================================
/**
 * @brief 把某个文件所在**目录**的目录项落盘
 * @note rename(2) 改的是父目录里的目录项：数据页与目录项各有各的脏页，只 fsync
 *       文件本身，断电后仍可能出现"目录项已生效、数据块还没落"（长度 0 的
 *       config.json）或"数据已落、改名没留住"（回滚成旧内容 + 一个孤儿 .tmp）。
 *       POSIX 里能把这次改名持久化的手段只有对目录 fd 调 fsync。
 *       非 Unix 平台跳过（本仓只出 rk3588 Linux，此处仅为不破坏别的平台编译）。
 */
static void fsyncParentDir(const QString &filePath)
{
#ifdef Q_OS_UNIX
    const QString dirPath = QFileInfo(filePath).absolutePath();
    const int fd = ::open(QFile::encodeName(dirPath).constData(), O_RDONLY | O_DIRECTORY);
    if (fd < 0) {
        qWarning() << "[ConfigManager] 打开配置目录以 fsync 失败:" << dirPath << strerror(errno);
        return;
    }
    if (::fsync(fd) != 0) {
        qWarning() << "[ConfigManager] 配置目录 fsync 失败:" << dirPath << strerror(errno);
    }
    ::close(fd);
#else
    Q_UNUSED(filePath);
#endif
}

/**
 * @brief 把 root_ 整体序列化写回 configPath_（**调用方必须已持有 mutex_**）
 * @note ⚠ 前置条件违反就是死锁：std::mutex 不可重入，公开接口（save/getter/setter）
 *       内部已加锁，在那些路径上再调本函数会二次加锁自锁。
 *       这也是 saveUnsafe() 不放进 public 的原因——见 ConfigManager.h 顶部第 2 条。
 * @note 原子写：tmp + fsync + rename(2) + fsync(目录)。
 *       崩溃只会留下 .tmp 残片，正式文件恒为某一次完整写入；失败时打 qWarning。
 */
bool ConfigManager::saveUnsafe()
{
    // 原子写（审计 P1-9 + 2026-12-08 审查 §1 补强）：先写 <config>.tmp，
    // 成功落盘后 rename(2) 覆盖目标。
    // POSIX 的 rename 对同目录文件是原子的——进程哪怕死在写的中途，磁盘上的
    // config.json 恒为某一次完整写入的版本。但"原子"只保证看不到半截内容，
    // 不保证看得见内容：只 flush 不 fsync 时，rename 可以先生效、数据块还停在
    // 页缓存里，板端断电后拿到的就是一个 0 字节的 config.json，整份配置回出厂默认。
    const QString tmpPath = configPath_ + QStringLiteral(".tmp");
    QFile file(tmpPath);
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        qWarning() << "[ConfigManager] 打开临时文件失败:" << tmpPath << file.errorString();
        return false;
    }
    const QByteArray payload = QJsonDocument(root_).toJson(QJsonDocument::Indented);
    if (file.write(payload) != payload.size() || !file.flush()) {
        qWarning() << "[ConfigManager] 配置写临时文件失败:" << file.errorString();
        file.close();
        QFile::remove(tmpPath);
        return false;
    }
#ifdef Q_OS_UNIX
    // 两处 fsync 失败都只告警、不放弃改名：数据已经写完，此时不替换反而把配置
    // 停在"界面上改过、文件里没生效"的更坏状态；断电是概率问题，不该拿确定性
    // 的功能失效去换。
    if (::fsync(static_cast<int>(file.handle())) != 0) {
        qWarning() << "[ConfigManager] 配置临时文件 fsync 失败:" << tmpPath << strerror(errno);
    }
#endif
    file.close();
    if (::rename(QFile::encodeName(tmpPath).constData(),
                 QFile::encodeName(configPath_).constData()) != 0) {
        qWarning() << "[ConfigManager] 配置原子替换失败:" << configPath_
                   << strerror(errno);
        QFile::remove(tmpPath);
        return false;
    }
    fsyncParentDir(configPath_);
    return true;
}

// ============================================================================
// 将当前配置保存到 JSON 文件
// ============================================================================
// 使用 Indented 格式写入，便于人工阅读和编辑
// ============================================================================
void ConfigManager::save()
{
    std::lock_guard<std::mutex> lock(mutex_);
    saveUnsafe();
}
