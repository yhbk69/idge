/**
 * @file ConfigManager_services.cpp
 * @brief 数据库、录制、报警上行、Pad 服务与 WebSocket 配置。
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

bool ConfigManager::storeDetections() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return storeDetections_;  // 返回缓存值
}

/**
 * @brief 设置是否启用检测数据存储
 * @param enabled: true=启用，false=禁用
 */
void ConfigManager::setStoreDetections(bool enabled)
{
    std::lock_guard<std::mutex> lock(mutex_);
    QJsonObject db = root_["database"].toObject();
    db["storeDetections"] = enabled;
    root_["database"] = db;
    storeDetections_ = enabled;  // 更新缓存
}

/**
 * @brief 获取检测数据保留天数
 * @return: 保留天数（默认 30 天）
 */
int ConfigManager::detectionRetentionDays() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return detectionRetentionDays_;  // 返回缓存值
}

/**
 * @brief 设置检测数据保留天数
 * @param days: 保留天数
 */
void ConfigManager::setDetectionRetentionDays(int days)
{
    std::lock_guard<std::mutex> lock(mutex_);
    days = qBound(1, days, 365);  // 限制范围 1 ~ 365 天
    QJsonObject db = root_["database"].toObject();
    db["detectionRetentionDays"] = days;
    root_["database"] = db;
    detectionRetentionDays_ = days;  // 更新缓存
}

// ============================================================================
// recording 段：报警视频环形缓冲录制（硬件编码）
// ----------------------------------------------------------------------------
// 均为只读 getter：录制参数在解码器启动时一次性注入 VideoRecorder，
// 运行期改动不会重建编码器，因此不提供 setter（避免"改了不生效"的假接口）。
// 读取内存 root_，缺键回退到 makeRecordingDefaults() 的同一份默认值。
// ============================================================================
/**
 * @brief recording 段的取值辅助（本段五个 getter 都走它）
 * @note 每次现读 root_、不做缓存，所以与 updateCache() 那四个键不同：
 *       这里不存在"改了 JSON 但 getter 还是旧值"的窗口，只有"改了内存没 save"的窗口。
 */

/** @brief 是否开录制（缺键默认 **true**：报警必带片段是需求验收项，见 README §三①） */
bool ConfigManager::recordingEnabled() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return recordingSection(root_).value("enabled").toBool(true);
}

/**
 * @brief 编码器选择，返回值**只可能是 "h264" 或 "hevc"**
 * @note 归一方向是刻意的：除 "h264" 外的一切取值（含拼错的 "H265"/"hevc_rkmpp"/空串）
 *       都落到 hevc。理由是这两个值最终只是拼成 "<codec>_rkmpp" 去查编码器，
 *       透传一个拼错的值会得到"打开编码器失败"这种很难归因的错误，
 *       而归一到主用档（带宽减半的那一个）最坏也只是"跟配置预期不一致"。
 *       ⚠ 大小写敏感："H264" 会被归一成 hevc，不是 h264。
 */
QString ConfigManager::recordingCodec() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    QString codec = recordingSection(root_).value("codec").toString("hevc");
    return codec == "h264" ? codec : QStringLiteral("hevc");
}

/**
 * @brief 环形缓冲区时长（秒），qBound(1, 缺省 8, 60)
 * @note 【8 的来源】报警窗口是"前 3 + 后 2 = 5 秒"，但环按**包数**算
 *       （buffer_seconds × 流报帧率），入包节拍被 pacer 限到 ≤30fps，
 *       再叠加 gop_seconds=1 的关键帧对齐最坏吃掉前向 1 秒 —— 5 秒是零余量卡边，
 *       所以缺省给 8。⚠ config_example.json 模板里写的是 5，照模板装的新板拿到 5
 *       （模板值优先于缺省兜底）；这条不一致本轮只记录、未改值。
 * @note 上界 60 是内存护栏：环按**包数**存（maxPackets_ = bufferSeconds × cfg_.fps），
 *       60 秒 × 2Mbps ≈ 15MB/通道，四路常驻就是这个量级；下界 1 保证环里至少装得下
 *       一个 GOP（gop_seconds 缺省 1）。
 * @note ⚠ 兜底值有两处且**不同数**：本 getter 缺键回 8，VideoRecorder 构造函数里
 *       `bufferSeconds<=0` 回的是 5。后者只在手工拼 RecorderConfig（不经本 getter）时
 *       才命中——从 config.json 这条链进不来（本函数恒 ≥1）。改默认时两处一起看。
 * @note 与片段窗口的匹配只在 setRecordingConfig() 里做一次 qWarning 提示，
 *       不自动抬升——真配小了，报警片段的"前 3 秒"会被新包覆盖而截断。
 */
int ConfigManager::recordingBufferSeconds() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return qBound(1, recordingSection(root_).value("buffer_seconds").toInt(8), 60);
}

/**
 * @brief CBR 目标码率（bps），qBound(200000, 缺省 2000000, 16000000)
 * @note 区间即 config/README.md 里 recording.bitrate 声明的"20 万~1600 万"。
 * @note ⚠ **这一档是本仓唯一的护栏**：本段四个数值键里只有 bitrate 在
 *       VideoRecorder 构造函数里没有 <=0 兜底（那里只兜 fps/bufferSeconds/gopSeconds），
 *       值又被直接赋给 codecCtx_->bit_rate 且 rc_mode=1（CBR）——
 *       透传一个 0 或负数进去，CBR 拿到的目标码率就是无意义的，
 *       表现为编码器 init 失败→整条录制被 reset() 关掉，而日志只说 "recording disabled"。
 *       所以出格值必须在配置层就死掉，不能指望下游。
 * @note 默认 2 Mbps 是"1080p 片段够看清工服/人脸"的那一档，不是画质最优值；
 *       调它之前先想清楚环容量（buffer_seconds×fps 按包数存）与 eMMC 写带宽。
 */
int ConfigManager::recordingBitRate() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return qBound(200000, recordingSection(root_).value("bitrate").toInt(2000000), 16000000);
}

/**
 * @brief 关键帧间隔（秒），qBound(1, 缺省 1, 10)
 * @note 缺省取 1 的理由是**报警片段起点对齐误差 ≤1 秒**：dump 时窗口会自动对齐到
 *       窗口内第一个 IDR，GOP 越大截得越短（见 video_recorder.cpp 里
 *       `gop_size = fps * gopSeconds` 那行的注释）。
 * @note 下界 1 不是编码器约束：video_recorder.cpp 自己还会把 <=0 兜成 1，
 *       这里再夹一层是为了让"配置里看到的数"与"进编码器的数"是同一个，
 *       不然会出现 JSON 写 0、日志打 1 的两套口径。
 * @note 上界 10 的实际风险在别处：GOP 秒数若大于 buffer_seconds，环里可能
 *       一个关键帧都没有，片段起点就找不到 IDR 可对齐。
 */
int ConfigManager::recordingGopSeconds() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return qBound(1, recordingSection(root_).value("gop_seconds").toInt(1), 10);
}

// ============================================================================
// alarm_uplink 段：报警上行（报警信息走 JSON；截图与片段按 media_transport 二选一，
//                  默认本机 http 文件服务出地址，另一档是 WS 二进制分块帧）
// ----------------------------------------------------------------------------
// 与 recording 段同为只读 getter：这些值在 AlarmUplink::attach() 时一次性读取，
// 运行期改动不重建状态机，因此不提供 setter（避免"改了不生效"的假接口）。
// http 服务本体更不允许运行期重开：ZLM 的 mk_env_init 是进程级一次、stop 后不能再起
//（见 src/media/server/http_file_service.h），所以端口改了要重启进程。
// 缺键回退到 makeAlarmUplinkDefaults() 的同一份默认值。
// ⚠ migrate 只补**整个缺失的 alarm_uplink 段**，不往已有段里加键 —— 现场老 config.json
//   永远看不到 media_transport/media_http_port/media_base_url 这三键，靠的就是上面的缺键回退。
// ============================================================================

/**
 * @brief 本段的共享取值辅助；下面十个 getter 全部"每次现读 root_ + qBound 夹区间"
 * @note ⚠ 本段**没有任何 setter**，且 migrate 只补整段缺失的 alarm_uplink
 *       （见 migrateAlarmUplinkDefaults 注释）。所以现场那台跑过一次的 config.json
 *       里永远不会自动出现 media_transport/media_http_port/media_base_url 三键，
 *       它们全靠这里的缺省值兜住——"改了 JSON 没生效"要区分是键没写进去还是没重启。
 */

/** @brief 总开关（缺省 **false**：链路明文零鉴权且是往外发数据，必须人来打开；
 *         false 时 AlarmUplink 不订阅信号、不建线程、零分配） */
bool ConfigManager::alarmUplinkEnabled() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return alarmUplinkSection(root_).value("enabled").toBool(false);
}

/** @brief 第一段（报警信息）是否申报抓拍图（缺省 true；false = 只发文字，不发媒体计划） */
bool ConfigManager::alarmUplinkSendSnapshot() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return alarmUplinkSection(root_).value("send_snapshot").toBool(true);
}

/**
 * @brief 第二段是否申报视频片段（缺省 true）
 * @note 本 getter **不**判断 recording.enabled。"录制关了就自动降级为不发片段"这件事
 *       发生在上行侧（见 config/README.md 的 alarm_uplink.send_clip 一条），
 *       base 域不去读另一个模块的开关，否则这里就成了第二个真值来源。
 */
bool ConfigManager::alarmUplinkSendClip() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return alarmUplinkSection(root_).value("send_clip").toBool(true);
}

/**
 * @brief ws_binary 档的单个二进制帧字节数，qBound(65536, 缺省 262144, 1048576)
 * @note 区间与默认值见 config/README.md（64KB~1MB、256KB）。默认 256KB 的依据是
 *       "Qt 出站按一次调用=一个整帧"的写法：分块大小就是帧大小，所以只有对端
 *       maxFrameSize 更小时才需要调小，不需要在代码里加切分逻辑。
 * @note 仅 media_transport="ws_binary" 时被读；url 档一次都不会用到这个值。
 *       夹区间的原因与 recording.bitrate 同一条：透传一个 0 或负数进去，
 *       下游切分循环会直接退化成死循环或空帧，而那不是本模块能看出来的错。
 */
int ConfigManager::alarmUplinkChunkSize() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return qBound(65536, alarmUplinkSection(root_).value("chunk_size").toInt(262144), 1048576);
}

/**
 * @brief 等 uplink_ack 的超时（毫秒），qBound(2000, 缺省 15000, 60000)
 * @note **只有 expect_ack=true 才有意义**，而当前对端不回 ack、expect_ack 出厂 false，
 *       所以这个值今天不影响任何行为——改它之前先确认 expect_ack 真的开了。
 * @note 下界 2000：局域网内一次往返远小于此，再短就是在本机也在忙的时候误判超时重投。
 */
int ConfigManager::alarmUplinkAckTimeoutMs() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return qBound(2000, alarmUplinkSection(root_).value("ack_timeout_ms").toInt(15000), 60000);
}

/**
 * @brief 同一项最多重投几次，qBound(1, 缺省 3, 10)
 * @note 下界 1 = "至少试一次"，0 次没有语义（等价于关掉上行，那该由 enabled 决定）；
 *       超过上限判 failed 并打 warning，不会无限重试。
 */
int ConfigManager::alarmUplinkMaxAttempts() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return qBound(1, alarmUplinkSection(root_).value("max_attempts").toInt(3), 10);
}

/**
 * @brief 待发队列上限，qBound(1, 缺省 16, 64)
 * @note 满了**丢最旧**（与 ClipWriter/SnapWriter 同口径）。上界 64 是内存与
 *       "丢了也别丢太多"的折中：一条 alarm_info 只是 JSON，64 条不构成压力，
 *       但队列一深就说明链路早就断了，再攒下去只会发出一批过期报警。
 */
int ConfigManager::alarmUplinkMaxPending() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return qBound(1, alarmUplinkSection(root_).value("max_pending").toInt(16), 64);
}

/** @brief 是否要求对端回 uplink_ack 才算完成（缺省 false：当前对端不回，开了会把每项都吊住） */
bool ConfigManager::alarmUplinkExpectAck() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return alarmUplinkSection(root_).value("expect_ack").toBool(false);
}

// 媒体交付方式。原样返回字符串，认不认得由 uplink 侧判（base 域不依赖 biz 域的字面量）。
// 缺键或非 "ws_binary" 的一切取值都按 "url" 处理：url 是默认值，
// 而把拼错的 "Ws_Binary"/"wsbinary" 也当默认，比"静默不发消息"更容易在日志里被发现。
QString ConfigManager::alarmUplinkMediaTransport() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    const QString raw = alarmUplinkSection(root_).value("media_transport").toString("url").trimmed();
    return raw == QLatin1String("ws_binary") ? raw : QStringLiteral("url");
}

int ConfigManager::alarmUplinkMediaHttpPort() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    // 下界 1024 不是随手写的：板端 net.ipv4.ip_unprivileged_port_start=1024，
    // 给个 80 进去只会 bind 失败，然后现场排查人员对着"服务起不来"的日志一头雾水
    return qBound(1024, alarmUplinkSection(root_).value("media_http_port").toInt(8090), 65535);
}

QString ConfigManager::alarmUplinkMediaBaseUrl() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return alarmUplinkSection(root_).value("media_base_url").toString().trimmed();
}

// ============================================================================
// pad_server 段：Pad 接口 v1 的入站服务端（本机是 WS 服务端，Pad 连进来收报警）
// ----------------------------------------------------------------------------
// 与 alarm_uplink 同为只读 getter，不给 setter：监听口开开关关要走重启，
// 运行期"改了立刻生效"反而会把已连的 Pad 踢掉却看不出原因。
// ⚠ port 与 alarm_uplink.media_http_port（内嵌 http 文件服务）不是同一个口：
//   前者是 WS 入站（8900），后者是媒体字节出站（8090）。对方给的 A4 分配是
//   「8899 给 /api/ HTTP、WS 走 8900」，所以本机三个口各管一件事，谁也不抢谁。
// ============================================================================

/**
 * @brief pad_server 段的共享取值辅助（六个 getter 都是"现读 root_ + 缺键兜底"）
 * @note 全段**只有 getter**：监听口开开关关要走重启，运行期"改了立刻生效"只会让现场
 *       看不出 Pad 到底连的是哪个口（理由见本函数上方注释与 config/README.md）。
 *       加 setter 之前先解决"已连的 Pad 怎么办"，否则就是个假开关。
 */

/** @brief 是否启用 Pad 入站服务端（缺省 **true**，2026-11-04 起；显式 false 才关。
 *         这是明文零鉴权的**入站**监听口，唯一的门是握手 Origin 白名单） */
bool ConfigManager::padServerEnabled() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    // 缺键 = true（2026-11-04 起）：本机用途就是被 Pad 连，默认开着；关掉要显式写 false。
    return padServerSection(root_).value("enabled").toBool(true);
}

/**
 * @brief Pad WS 监听端口，qBound(1024, 缺省 8900, 65535)
 * @note 下界 1024 与 alarmUplinkMediaHttpPort() 同一条理由：板端 uid 1000 +
 *       net.ipv4.ip_unprivileged_port_start=1024，特权口 bind 不上，挡在配置层。
 * @note A4（2026-11-04 对方答复）：**8899 归 `http://<host>:8899/api/`，WS 用 `ws://<host>:8900/`**。
 *       规约 §2.1 原文把两个都写成 8899 占位，在这套栈上做不到（`QWebSocketServer` 独占一只监听器），
 *       现在按拆口解决。媒体字节出站仍是 `alarm_uplink.media_http_port`（8090），第三个口，互不冲突。
 * @warning 现场 `data/config.json` 里若**显式写了 `"port": 8899`**，改默认值对它无效，
 *          WS 会继续占住对方分配给 `/api/` 的口——换口必须连那份配置一起改。
 */
int ConfigManager::padServerPort() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    // 与 media_http_port 同一条下界理由：1024 以下在本机 bind 不上，不如挡在配置层
    return qBound(1024, padServerSection(root_).value("port").toInt(8900), 65535);
}

/**
 * @brief qr_login 段（扫码登录校验档；缺段 = 全默认，即不比对本机当前计划）
 * @note 当前只比对本机计划，因此只有一个键。
 *       将来补验签时，公钥随安装配置下发、**不能放进二维码**（§7）。
 */

QString ConfigManager::qrLoginExpectedTaskId() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return qrLoginSection(root_).value("expected_task_id").toString().trimmed();
}

// ========== pad_server 的 setter（调试设置页用，2026-11-05） ==========
// 六个键一次写进同一段再 save()：界面点一次"保存并应用"要么全生效、要么全不生效。
// 范围键在这里 qBound，与 getter 同一条判据（下界 1024 的理由见 padServerPort）。
void ConfigManager::setPadServerEnabled(bool enabled)
{
    std::lock_guard<std::mutex> lock(mutex_);
    QJsonObject pad = padServerSection(root_);
    pad["enabled"] = enabled;
    root_["pad_server"] = pad;
}

void ConfigManager::setPadServerPort(int port)
{
    std::lock_guard<std::mutex> lock(mutex_);
    QJsonObject pad = padServerSection(root_);
    pad["port"] = qBound(1024, port, 65535);
    root_["pad_server"] = pad;
}

void ConfigManager::setPadServerPath(const QString &path)
{
    std::lock_guard<std::mutex> lock(mutex_);
    QString raw = path.trimmed();
    if (raw.isEmpty())
        raw = QStringLiteral("/");
    if (!raw.startsWith(QLatin1Char('/')))
        raw.prepend(QLatin1Char('/'));
    QJsonObject pad = padServerSection(root_);
    pad["ws_path"] = raw;
    root_["pad_server"] = pad;
}

void ConfigManager::setPadServerDeviceId(const QString &deviceId)
{
    std::lock_guard<std::mutex> lock(mutex_);
    QJsonObject pad = padServerSection(root_);
    pad["device_id"] = deviceId.trimmed();
    root_["pad_server"] = pad;
}

void ConfigManager::setPadServerMediaBaseUrl(const QString &baseUrl)
{
    std::lock_guard<std::mutex> lock(mutex_);
    QJsonObject pad = padServerSection(root_);
    pad["media_base_url"] = baseUrl.trimmed();
    root_["pad_server"] = pad;
}

void ConfigManager::setPadServerSyncLimit(int limit)
{
    std::lock_guard<std::mutex> lock(mutex_);
    QJsonObject pad = padServerSection(root_);
    pad["sync_limit"] = qBound(1, limit, 5000);
    root_["pad_server"] = pad;
}

// ============================================================================
// pad_http 段：Pad 接口 v1 的 HTTP `/api/` 面（§4 处置 / §5 围栏 / §6 视频 / §7 设备）
// ----------------------------------------------------------------------------
// 与 pad_server 分开的理由不是"两个开关好看"，是**两台服务端生命周期不同**：
//   pad_server = QWebSocketServer，能关能开；pad_http = QTcpServer，也能关能开；
//   但两者端口不同、失败原因不同，混在一个开关里就会出现"想关报警面却把围栏写面也关了"。
// 三条 getter 的范围判据都写在这里而不是界面里，理由与 padServerPort 相同：
//   下界 1024（板端 uid 1000 + ip_unprivileged_port_start=1024，特权口 bind 不上），
//   上界由本函数 qBound，界面那侧的 QSpinBox 只是让它点不出越界的值，不是第二道判据。
// ============================================================================


/** @brief 是否启用 HTTP `/api/` 面（缺键 **true**，与 pad_server 同一天定案的口径） */
bool ConfigManager::padHttpEnabled() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return padHttpSection(root_).value("enabled").toBool(true);
}

/**
 * @brief HTTP 监听端口，qBound(1024, 缺省 8899, 65535)
 * @note 8899 是 A4（2026-11-04 对方答复）分给 `http://<host>:8899/api/` 的那个口。
 *       规约 §2.1 原文把 WS 与 `/api/` 都写成 8899 占位，那在这套栈上做不到
 *       （两只监听器不能同口），所以本机现在是三个口：
 *       8899=HTTP `/api/`、8900=Pad WS、8090=报警媒体静态文件。
 */
int ConfigManager::padHttpPort() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return qBound(1024, padHttpSection(root_).value("port").toInt(8899), 65535);
}

/** @brief 请求正文上限（MB），qBound(1, 缺省 26, 100)。26 = §4.2 五张 5MB 照片 + JSON 余量 */
int ConfigManager::padHttpMaxBodyMb() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return qBound(1, padHttpSection(root_).value("max_body_mb").toInt(26), 100);
}

/**
 * @brief liveUrl 是否保留 `user:pass@`，缺省 **false**（剥掉）
 * @note 为什么默认关：§6.1 让 Pad 直接播这个地址，于是它会出现在对端的日志、缓存与界面里。
 *       "局域网零鉴权"是 §2.3 认了的**这台设备**的口径，不等于把每台摄像头的口令也发出去。
 *       关掉之后 Pad 拿到的是无凭据地址，多半播不起来——那是可见的失败，比口令出门好处理。
 */
bool ConfigManager::padHttpExposeStreamCredentials() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return padHttpSection(root_).value("expose_stream_credentials").toBool(false);
}

/** @brief 围栏 apply 时是否渲染合成画面 PNG，缺省 true（§5.3 要求 apply 必返 frameUrl） */
bool ConfigManager::padHttpFenceFrames() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return padHttpSection(root_).value("fence_frames").toBool(true);
}

/**
 * @brief §4.1 的处置选项数组；**空数组 = 调用方用代码内置那两条**
 * @note 这里不校验元素形状：校验在 §4.1 的路由里做一次（那里能直接回 500/3001 并说清是哪条），
 *       在配置层校验就只能打一条 qWarning，现场对着配置文件看不出哪个键拼错了。
 */
QJsonArray ConfigManager::padHttpDisposeOptions() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return padHttpSection(root_).value("dispose_options").toArray();
}

void ConfigManager::setPadHttpEnabled(bool enabled)
{
    std::lock_guard<std::mutex> lock(mutex_);
    QJsonObject http = padHttpSection(root_);
    http["enabled"] = enabled;
    root_["pad_http"] = http;
}

void ConfigManager::setPadHttpPort(int port)
{
    std::lock_guard<std::mutex> lock(mutex_);
    QJsonObject http = padHttpSection(root_);
    http["port"] = qBound(1024, port, 65535);
    root_["pad_http"] = http;
}

void ConfigManager::setPadHttpMaxBodyMb(int megabytes)
{
    std::lock_guard<std::mutex> lock(mutex_);
    QJsonObject http = padHttpSection(root_);
    http["max_body_mb"] = qBound(1, megabytes, 100);
    root_["pad_http"] = http;
}

void ConfigManager::setPadHttpExposeStreamCredentials(bool expose)
{
    std::lock_guard<std::mutex> lock(mutex_);
    QJsonObject http = padHttpSection(root_);
    http["expose_stream_credentials"] = expose;
    root_["pad_http"] = http;
}

void ConfigManager::setPadHttpFenceFrames(bool render)
{
    std::lock_guard<std::mutex> lock(mutex_);
    QJsonObject http = padHttpSection(root_);
    http["fence_frames"] = render;
    root_["pad_http"] = http;
}

void ConfigManager::setPadHttpDisposeOptions(const QJsonArray &options)
{
    std::lock_guard<std::mutex> lock(mutex_);
    QJsonObject http = padHttpSection(root_);
    http["dispose_options"] = options;
    root_["pad_http"] = http;
}

// ============================================================================
// pad_rtsp 段：带检测框视频的 RTSP 直播分发（详见 src/media/server/rtsp_live_service.h）
// ============================================================================

bool ConfigManager::padRtspEnabled() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return padRtspSection(root_).value("enabled").toBool(true);
}

int ConfigManager::padRtspPort() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return qBound(1024, padRtspSection(root_).value("port").toInt(8554), 65535);
}

// ============================================================================
// alarm 段：报警等级按类型配置（alarm.levels，键 = alarmType）
// ============================================================================

/**
 * @brief 取某报警类型的等级（1紧急 2重要 3一般 4提示）
 * @param alarmType 报警类型，如 "detection" / "fence_in" / "fence_out"
 * @return 配置的等级；未配置的类型回落 3（一般），并夹到 [1,4] 区间。
 *         目的：等级从服务端下发到 config.json 的 alarm.levels，保证所有报警都有等级，
 *         由服务端下发。
 */
int ConfigManager::alarmLevel(const QString &alarmType) const
{
    std::lock_guard<std::mutex> lock(mutex_);
    const QJsonObject levels = alarmSection(root_)["levels"].toObject();
    const int lv = levels.value(alarmType).toInt(3);
    return qBound(1, lv, 4);
}

// alarm.track 段三键的统一读法：缺省回默认；非正数/超上界视为非法，
// 打 qWarning 后同样回默认——和 camera_size 那批键一个口径，不静默吞错配。

double ConfigManager::alarmTrackMinSeconds() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return readAlarmTrackNumber(root_, "minSeconds", 1.0, 60.0);
}

int ConfigManager::alarmTrackMinHits() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return (int)readAlarmTrackNumber(root_, "minHits", 3.0, 100.0);
}

double ConfigManager::alarmTrackKeepSeconds() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return readAlarmTrackNumber(root_, "keepSeconds", 3.0, 60.0);
}

/**
 * @brief Pad WS 路径，返回值**保证以 '/' 开头**（空串回落 "/"）
 * @note ⚠ 这个值只进日志。QWebSocketServer 不按路径筛连接，Pad 连哪条路径都能握手成功，
 *       因此 "/ws" 不限制其他路径，路径不用于访问控制。
 * @note 补前导 '/' 是为了日志与 v1 文档里的写法对得上（文档一律写带斜杠的路径）。
 */
QString ConfigManager::padServerPath() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    const QString raw = padServerSection(root_).value("ws_path").toString(QStringLiteral("/")).trimmed();
    if (raw.isEmpty()) {
        return QStringLiteral("/");
    }
    return raw.startsWith(QLatin1Char('/')) ? raw : QStringLiteral("/") + raw;
}

/**
 * @brief hello_ack.deviceId 的显式覆盖值
 * @return **空串 = 不覆盖**，由 pad::defaultDeviceId() 按 /etc/machine-id 前 12 位派生
 *         （本机实测 EDGE-1030A3F99414）。该键在报文里**一定出现**——v1 §13.1.3 规定必填，
 *         "留空"只是"用派生值"而不是"不发这个字段"。填了就赢。
 */
QString ConfigManager::padServerDeviceId() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return padServerSection(root_).value("device_id").toString().trimmed();
}

/**
 * @brief 证据 URL 前缀覆盖（空 = 复用内嵌 http 文件的自动地址）
 * @note 与 alarmUplinkMediaBaseUrl() 是两个独立键，读谁由消费者决定；
 *       都留空时两者都会指向同一个内嵌服务，写了哪个就以哪个为准。
 *       对端只能经 NAT/反代访问时必须写死——自动口径取的是本机网卡地址，够不到。
 */
QString ConfigManager::padServerMediaBaseUrl() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return padServerSection(root_).value("media_base_url").toString().trimmed();
}

/**
 * @brief 一次 sync_result 最多带几条，qBound(1, 缺省 500, 5000)
 * @note 500 与上界 5000 都是本仓自定的数（config/README.md：v1 没给分页规则，先设上限），
 *       **不是协议里的值**——将来 v1 补了分页口径要以协议为准重看这两个数。
 * @note 游标取"本次返回里的最大 update_time"，所以截断不会漏下一批：
 *       下界夹到 1 语义仍然正确，只是要多来回几次。
 */
int ConfigManager::padServerSyncLimit() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return qBound(1, padServerSection(root_).value("sync_limit").toInt(500), 5000);
}

// ==========================================
// WebSocket 配置
// ==========================================

/**
 * @brief Pad↔Aibox 客户端的服务器地址（如 "ws://192.168.1.100:8765"）
 * @return 缺键/未配返回**空串**，空串 = 整条链路不启动（这是"关"的唯一种写法）
 * @note ⚠ 只能填 `ws://`。`wss://` 在本机不可用：Qt 的 OpenSSL 符号缺口未适配
 *       （见根 README 第 11 条），填了会连不上而不是报"不支持 TLS"。
 *       因此这条链路是明文 + 零鉴权，配置层不做校验也不拦。
 * @note 本键是 websocket 段里**唯一有 setter** 的（调试设置页可直接编辑），
 *       另两个间隔键没有控件、只能改 JSON。
 */
QString ConfigManager::wsServerUrl() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return root_["websocket"].toObject()["server_url"].toString();
}

/** @brief 写服务器地址；本函数不判空也不校验 scheme，空串同样能写进内存再 save() 落盘 */
void ConfigManager::setWsServerUrl(const QString &url)
{
    std::lock_guard<std::mutex> lock(mutex_);
    QJsonObject ws = root_["websocket"].toObject();
    ws["server_url"] = url;
    root_["websocket"] = ws;
}

/**
 * @brief 应用层心跳周期（秒），缺省 30
 * @note 审计 P3-20 起加 qBound(1,·,3600)：消费侧是 `heartbeatTimer_->start(interval * 1000)`
 *       （ws_client.cpp:224），QTimer 传 0 等于把心跳变忙循环；现场手改 JSON
 *       写 0 的合理意图就是"别发心跳"，这里钳到下限 1 秒而非关心跳——
 *       要彻底关心跳请置 websocket.enabled=false，别让 0 兼职两种语义。
 * @note 无界面控件，只能改 JSON 后重启。
 */
int ConfigManager::wsHeartbeatInterval() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return qBound(1, root_["websocket"].toObject()["heartbeat_interval"].toInt(30), 3600);
}

/**
 * @brief 非主动断开后的重连延时（秒），缺省 5
 * @note 同 wsHeartbeatInterval()：0 会走到 `reconnectTimer_->start(0)`
 *       （ws_client.cpp:251）疯狂重连，已钳到 [1, 3600]（P3-20）。
 *       只在 !stopping_（非用户主动停）时被读，主动 stop 不会重连。
 */
int ConfigManager::wsReconnectInterval() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    return qBound(1, root_["websocket"].toObject()["reconnect_interval"].toInt(5), 3600);
}

// ========== 智能识别配置 ==========

QString ConfigManager::smartRecognitionCamera() const
{
    // 配置显式给出则以配置为准（可填设备节点、本地视频、RTSP，便于无摄像头自测）
    QString configured;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        configured = root_["smartRecognition"].toObject()["camera"].toString();
    }
    if (!configured.isEmpty()) return configured;

    // 缺省时实探测摄像头节点（MJPEG 优先，CSI/rkisp 的 NV12、YUYV 也算），
    // 避免写死编号在换硬件/重启后失效
    const QString probed = probeCameraNode();
    if (!probed.isEmpty()) return probed;

    qWarning() << "smartRecognition.camera is unset and no usable camera node was found;"
                  " falling back to /dev/video0";
    return QStringLiteral("/dev/video0");
}

// 智能识别/扫码摄像头的采集尺寸。默认值即 kDefaultCameraSize（"帧率优先"那一档）。
QString ConfigManager::smartRecognitionCameraSize() const
{
    QString configured;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        configured = root_["smartRecognition"].toObject()["camera_size"].toString();
    }
    if (configured.trimmed().isEmpty())
        return QString::fromLatin1(kDefaultCameraSize);

    // "WxH"，两轴都必须是 8 的倍数：本机 rkisp mainpath 的 stepwise 范围写的就是
    // step 8/8，给了非 8 倍数会被 S_FMT 拒掉，表现成"摄像头打不开"而不是一句尺寸不对。
    const QStringList parts = configured.trimmed().split(QLatin1Char('x'));
    bool okW = false;
    bool okH = false;
    const int w = parts.size() == 2 ? parts.at(0).trimmed().toInt(&okW) : -1;
    const int h = parts.size() == 2 ? parts.at(1).trimmed().toInt(&okH) : -1;
    if (!okW || !okH || w < 320 || w > 4224 || h < 240 || h > 3136) {
        qWarning() << "smartRecognition.camera_size 不可用:" << configured
                   << "应为 \"宽x高\"（宽 320..4224、高 240..3136）; 回退"
                   << kDefaultCameraSize;
        return QString::fromLatin1(kDefaultCameraSize);
    }

    const int alignedW = w & ~7;
    const int alignedH = h & ~7;
    if (alignedW != w || alignedH != h) {
        qWarning() << "smartRecognition.camera_size" << configured
                   << "不是 8 的倍数，已对齐到" << alignedW << 'x' << alignedH;
    }
    return QStringLiteral("%1x%2").arg(alignedW).arg(alignedH);
}

ConfigManager::ClipWindow ConfigManager::clipWindow() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    const auto r = recordingSection(root_);
    return {qBound(0, r.value("pre_seconds").toInt(3), 30),
            qBound(1, r.value("post_seconds").toInt(2), 30)};
}

bool ConfigManager::saveRecording(bool enabled, int pre, int post)
{
    if (pre < 0 || pre > 30 || post < 1 || post > 30) return false;
    std::lock_guard<std::mutex> lock(mutex_);
    const auto old = root_;
    auto r = recordingSection(root_);
    r["enabled"] = enabled;
    r["pre_seconds"] = pre;
    r["post_seconds"] = post;
    root_["recording"] = r;
    if (saveUnsafe()) return true;
    root_ = old;
    return false;
}
