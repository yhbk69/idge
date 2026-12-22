#ifndef CONFIGMANAGER_P_H
#define CONFIGMANAGER_P_H

// 配置管理器内部共用的 JSON 读写辅助函数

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
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <linux/videodev2.h>

namespace {

/**
 * @brief 探测可用的摄像头 /dev/videoN 节点
 *
 * 为什么要探测而不是写死：节点号由内核按探测顺序分配，换 USB 口、插拔、
 * 换 ISP/CSI 接线或换内核后都会漂移，因此运行时探测。
 *
 * 两档结果（按优先级）：
 *   - 首选 MJPEG：USB UVC 摄像头的常态，CameraPreviewDecoder 可直接零重编码
 *     落盘原始码流抓拍；
 *   - 次选 NV12/YUYV/UYVY：RK3588 的 CSI 摄像头（ov13855 之类）经 rkisp
 *     mainpath 出来就是这两种裸格式，且**不提供 MJPEG**，只认 MJPEG 会把
 *     物理摄像头整个漏掉；rkcif 那些只出 10-bit Bayer 的节点则被排除，
 *     因为选中也会在 avformat_open_input 处失败。
 * @return 找到 MJPEG 节点立即返回；否则返回第一个裸格式采集节点；全无返回空串
 */
QString probeCameraNode()
{
    QDir dev(QStringLiteral("/dev"));
    const QStringList names = dev.entryList(QStringList(QStringLiteral("video*")), QDir::System);

    // 按尾号数值升序（字典序会让 video10 排在 video2 前，选中"最远"的节点）
    auto nodeNumber = [](const QString &name) {
        int i = name.size();
        while (i > 0 && name[i - 1].isDigit()) --i;
        return i == name.size() ? -1 : name.mid(i).toInt();
    };
    QStringList sorted = names;
    std::sort(sorted.begin(), sorted.end(), [&nodeNumber](const QString &a, const QString &b) {
        return nodeNumber(a) < nodeNumber(b);
    });

    QString raw_format_node;  // 次选：只出裸格式的节点（CSI 走 rkisp 的摄像头）
    for (const QString &name : sorted) {
        const QString path = dev.absoluteFilePath(name);
        const int fd = ::open(path.toLocal8Bit().constData(), O_RDWR | O_NONBLOCK);
        if (fd < 0) continue;

        v4l2_capability cap{};
        const bool can_capture = ioctl(fd, VIDIOC_QUERYCAP, &cap) == 0 &&
                                 (cap.capabilities & (V4L2_CAP_VIDEO_CAPTURE |
                                                      V4L2_CAP_VIDEO_CAPTURE_MPLANE));
        bool serves_mjpeg = false;
        bool serves_raw = false;
        if (can_capture) {
            v4l2_fmtdesc fmt{};
            fmt.type = (cap.capabilities & V4L2_CAP_VIDEO_CAPTURE_MPLANE)
                           ? V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE
                           : V4L2_BUF_TYPE_VIDEO_CAPTURE;
            while (ioctl(fd, VIDIOC_ENUM_FMT, &fmt) == 0) {
                if (fmt.pixelformat == V4L2_PIX_FMT_MJPEG) { serves_mjpeg = true; break; }
                if (fmt.pixelformat == V4L2_PIX_FMT_NV12 ||
                    fmt.pixelformat == V4L2_PIX_FMT_YUYV ||
                    fmt.pixelformat == V4L2_PIX_FMT_UYVY) {
                    serves_raw = true;
                }
                ++fmt.index;
            }
        }
        ::close(fd);
        if (serves_mjpeg) return path;
        if (serves_raw && raw_format_node.isEmpty()) raw_format_node = path;
    }
    return raw_format_node;
}

// 智能识别/扫码摄像头的默认采集尺寸。"帧率优先"那一档：摄像头每帧的 CPU 颜色转换量、
// 喂给 ZBar 的像素量、OCR 抓下来的那张静图，三处都按这个数走。
static const char *const kDefaultCameraSize = "1280x720";

} // namespace

static QJsonObject makeRecordingDefaults();
static QJsonObject makeAlarmUplinkDefaults();
static QJsonObject makePadServerDefaults();
static QJsonObject makeAlarmDefaults();
static QJsonObject makeGeofenceDefaults();
// 流注册表的 JSON 互转（定义在"视频流注册表"一节，makeVideoDefaults 要先用一次）
static QJsonObject sourceToJson(const VideoSourceCfg &s);

// 新装现场的默认 video 段。直接按 V2 写，是为了让全新配置根本不进迁移分支
// （迁移分支只在读到老文件时才该跑一次）。
static QJsonObject makeVideoDefaults()
{
    // 一条自带的测试片作为注册表样板：全新安装的通道就写成"引用"，
    // 让现场第一眼看到的结构就是"流在 sources 里、通道只写 source_id"。
    // 解析出来的地址仍是 assets/test/192.mp4，所以这批改默认值不改变任何行为。
    VideoSourceCfg demo;
    demo.id = QStringLiteral("file-demo");
    demo.type = QStringLiteral("file");
    demo.url = QStringLiteral("assets/test/192.mp4");
    demo.note = QStringLiteral("仓库自带测试片（改这几路就改这一条）");
    demo.loop = true;
    demo.hardwareDecode = true;

    QJsonArray sources;
    sources.append(sourceToJson(demo));

    const QJsonArray kModels{"yolo11n-ppe"};
    QJsonArray channels;
    for (int ch = 0; ch < 4; ++ch) {
        channels.append(QJsonObject{{"channel", ch},
                                    {"source_id", demo.id},
                                    {"source", ""},
                                    {"note", ""},
                                    {"enabled", true},
                                    {"models", kModels}});
    }
    return QJsonObject{
        {"models", QJsonObject{
            {"yolo11n-ppe", QJsonObject{{"alarm_class", "un_helmet"},
                                        {"note", "PPE安全装备检测"}}},
            // 审计 P1-9（吸烟检测出厂两层全缺）：参数表必须带上一行，模型库才"收得下"
            // cigarette——resolveChannelSlots 只登记参数表里认识的 id。
            {"yolo11n-cigarette", QJsonObject{{"alarm_class", "cigarette"},
                                              {"note", "吸烟检测：挂进需要管控的通道 models 即生效"}}},
        }},
        {"sources", sources},
        {"channels", channels},
    };
}

static QString migrateOneModelPath(QString p)
{
    p = p.trimmed();
    if (p.isEmpty())
        return p;

    const int cut = p.indexOf("/model/");
    if (cut >= 0 && p.startsWith('/'))
        p = p.mid(cut + 1);  // "/xxx/model/yyy" → "model/yyy"

    return p;
}

static QString pathToLibraryId(const QString &rawPath)
{
    const QString p = rawPath.trimmed();
    if (p.isEmpty())
        return QString();

    // 相对写法 "model/library/<id>/model.rknn" 前面没有 '/'，补一个再统一找标记，
    // 统一绝对路径与相对路径的解析
    const QString marked = QLatin1Char('/') + QDir::fromNativeSeparators(p);
    static const QString kMark = QStringLiteral("/model/library/");
    const int at = marked.indexOf(kMark);
    if (at < 0)
        return QString();

    const QString tail = marked.mid(at + kMark.size());
    const int slash = tail.indexOf('/');
    if (slash <= 0)
        return QString();
    // 只认库规范命名：目录名就是 id，模型文件名固定 model.rknn
    if (tail.mid(slash + 1) != QLatin1String("model.rknn"))
        return QString();
    return tail.left(slash);
}

static bool libraryHasClass(const QString &libId, const QString &cls)
{
    QFile f(QStringLiteral("model/library/%1/labels.txt").arg(libId));
    if (!f.open(QIODevice::ReadOnly | QIODevice::Text))
        return false;
    QTextStream ts(&f);
    while (!ts.atEnd()) {
        if (ts.readLine().trimmed() == cls)
            return true;
    }
    return false;
}

static QStringList parseAlarmClasses(const QJsonValue &v);

static QJsonObject makeRecordingDefaults()
{
    return QJsonObject{
        {"enabled", true},           // 报警关联片段是需求验收项（requirements.md §三①），出厂即开
        {"codec", "hevc"},           // D2=b：主用 H.265（带宽减半）
        {"pre_seconds", 3},
        {"post_seconds", 2},
        {"buffer_seconds", 8},       // 环形缓冲区 8 秒：报警窗口是"前3+后2"共 5 秒，
                                     //   但缓冲区按**包数**算（buffer_seconds × 流报帧率），
                                     //   入包节拍被 pacer 限到 ≤30fps，再加 gop_seconds=1 的
                                     //   关键帧对齐最坏吃掉前向 1 秒 —— 5 秒是零余量卡边，故给 8
        {"bitrate", 2000000},        // 2 Mbps CBR
        {"gop_seconds", 1}           // 1 秒一个 IDR，报警片段起点对齐误差 ≤1s
    };
}

static QJsonObject makeGeofenceDefaults()
{
    return QJsonObject{
        {"enabled", true},          // 需求 §二③ 区域侵入是核心场景，出厂即开
        {"alarmClass", "person"},   // 与模板/内置 getter 默认一致
        {"throttleSeconds", 10}
    };
}

static QJsonObject makeAlarmUplinkDefaults()
{
    return QJsonObject{
        {"enabled", false},          // 总开关：false 时 AlarmUplink 不订阅、不建线程、零分配
        {"send_snapshot", true},     // 第一段（报警信息）里带上截图的传输计划
        {"send_clip", true},         // 第二段带视频片段；recording.enabled=false 时自动降级为不发
        {"media_transport", "url"},  // 媒体怎么交出去："url" = 本机起 http 文件服务、JSON 只发地址
                                     //   （默认）；"ws_binary" = 字节走 WS 二进制分块帧（已实测，
                                     //   但会占 GUI 线程写缓冲，且要求对端能收大帧，故不作默认）
        {"media_http_port", 8090},   // media_transport="url" 时内嵌 http 服务的监听口。
                                     //   取 8090 而非 80：板端 uid 1000 + ip_unprivileged_port_start=1024
        {"media_base_url", ""},      // 地址前缀，空 = 自动（内核默认路由 metric 最小那张口的 IPv4
                                     //   + 实际绑定端口；判据见 src/media/server/net_route.h）。
                                     //   多网卡猜错、或对端只能经 NAT/域名访问时在这里写死
        {"chunk_size", 262144},      // 二进制帧分块大小 256KB：Qt 出站按"一次调用=一个整帧"设计，
                                     //   对端 maxFrameSize 更小时调这里，不用改代码
        {"ack_timeout_ms", 15000},   // 等 uplink_ack 的超时（仅 expect_ack=true 时有意义）
        {"max_attempts", 3},         // 同一项最多重投几次，超过判 failed 并打 warning
        {"max_pending", 16},         // 待确认队列上限，满了丢最旧（与 ClipWriter/SnapWriter 同口径）
        {"expect_ack", false}        // 对端当前不回 uplink_ack；true 时必须等确认才算完成
    };
}

static QJsonObject makePadServerDefaults()
{
    return QJsonObject{
        {"enabled", true},         // true = listen 并订阅 AlarmManager；false = 完全不占口
        {"port", 8900},            // A4 已定（2026-11-04）：**WS 走 8900，8899 留给 /api/ HTTP**。
                                   //   两只监听器本来就不能同口（QWebSocketServer 独占一只），
                                   //   对方给的分配把这件事解开了；改默认值不动 media_http_port(8090)
        {"ws_path", "/"},          // 只进日志：QWebSocketServer 不按路径筛连接，Pad 连哪条路径都收
        {"device_id", ""},         // hello_ack.deviceId（例 EDGE-05-007）；空 = 该键省略
        {"media_base_url", ""},    // 证据 URL 前缀；空 = 用内嵌 http 服务的自动地址，
                                   //   http 服务没起来就不发地址（宁缺勿假）
        {"sync_limit", 500}        // 一次 sync_result 最多带几条。v1 没给分页规则，
                                   //   先设上限；游标取本次返回里的最大 update_time，不会漏下一批
    };
}

static QJsonObject makePadHttpDefaults()
{
    return QJsonObject{
        {"enabled", true},                  // 总开关
        {"port", 8899},                     // A4：8899=/api/、8900=WS、8090=媒体文件
        {"max_body_mb", 26},               // §4.2 五张 5MB 照片 + JSON 余量
        {"expose_stream_credentials", false},  // §6.1 的 liveUrl 默认剥掉视频源口令
        {"fence_frames", true},             // §5.3 apply 要渲染合成画面 PNG
        {"dispose_options", QJsonArray()},  // 空 = §4.1 用代码内置那四条措辞（alarm_labels::disposeOptions）
    };
}

static QJsonObject makePadRtspDefaults()
{
    return QJsonObject{
        {"enabled", true},
        {"port", 8554},
    };
}

static QJsonObject makeAlarmDefaults()
{
    return QJsonObject{
        {"levels", QJsonObject{
            {"detection", 3},   // 普通检测报警：一般
            {"fence_in", 1},    // 围栏闯入禁区：紧急
            {"fence_out", 1},   // 围栏离岗：紧急
            {"ladder_no_spotter", 2},  // 登高无人看护：重要
            {"fire_no_watcher", 2},    // 动火无人监护：重要
        }},
        // 普通检测报警的 track 限流阈值（语义见 alarm_track_gate.h）：
        // 同一目标连续存在 minSeconds 且命中 minHits 个推理批次才算一次事件、只报一条；
        // 消失超过 keepSeconds 再出现算新事件。
        {"track", QJsonObject{
            {"minSeconds", 1.0},
            {"minHits", 3},
            {"keepSeconds", 3.0},
        }},
    };
}

static QString builtinTaskDefaultModel(const QString &taskId);   // 定义在后半段（任务注册表），此处前置声明

static QStringList modelToTaskIds(const QString &id)
{
    const QString low = id.toLower();
    QStringList tasks;
    if (low.contains(QLatin1String("ppe")))
        tasks << QStringLiteral("ppe");
    if (low.contains(QLatin1String("cigarette")) || low.contains(QLatin1String("smoking")))
        tasks << QStringLiteral("smoking");
    if (low.contains(QLatin1String("ladder")))
        tasks << QStringLiteral("ladder_guard");
    if (low.contains(QLatin1String("fire")) || low.contains(QLatin1String("flame"))) {
        tasks << QStringLiteral("fire");
        tasks << QStringLiteral("fire_guard");
    }
    return tasks;
}

static QJsonObject channelObjectAt(const QJsonObject &video, int ch)
{
    const QJsonArray arr = video["channels"].toArray();
    if (ch >= 0 && ch < arr.size())
        return arr[ch].toObject();
    return QJsonObject();
}

static void writeChannelObject(QJsonObject &video, int ch, const QJsonObject &obj)
{
    QJsonArray arr = video["channels"].toArray();
    while (arr.size() <= ch) {
        arr.append(QJsonObject{{"channel", arr.size()},
                              {"source_id", ""},
                              {"source", ""},
                              {"note", ""},
                              {"enabled", true},
                              {"models", QJsonArray{}}});
    }
    arr[ch] = obj;
    video["channels"] = arr;
}

static void patchChannelField(QJsonObject &root, int ch, const QString &key, const QJsonValue &val)
{
    QJsonObject video = root["video"].toObject();
    QJsonObject obj = channelObjectAt(video, ch);
    obj[key] = val;
    if (!obj.contains("channel")) obj["channel"] = ch;
    writeChannelObject(video, ch, obj);
    root["video"] = video;
}

static VideoSourceCfg sourceFromJson(const QJsonObject &o)
{
    VideoSourceCfg s;
    s.id = o["id"].toString().trimmed();
    s.type = o["type"].toString().trimmed().toLower();
    // "mp4" 是本仓 gb28181 段用惯的词，与 caichao 版的 "file" 同义，收成一个口径，
    // 空串表示未指定类型，由 URL 前缀嗅探。
    if (s.type == QLatin1String("mp4"))
        s.type = QStringLiteral("file");
    s.url = o["url"].toString().trimmed();
    s.note = o["note"].toString();
    for (const auto &v : o["features"].toArray()) {
        const QString f = v.toString().trimmed();
        if (!f.isEmpty() && !s.features.contains(f))
            s.features.append(f);
    }
    s.width = o["width"].toInt(0);
    s.height = o["height"].toInt(0);
    s.fps = o["fps"].toInt(0);
    s.inputFormat = o["inputFormat"].toString().trimmed();
    s.loop = o["loop"].toBool(false);
    s.hardwareDecode = o["hardwareDecode"].toBool(true);   // 缺键 = 硬解，与改动前一致
    s.timeoutMs = o["timeoutMs"].toInt(0);
    s.reconnectMs = o["reconnectMs"].toInt(0);
    return s;
}

static QJsonObject sourceToJson(const VideoSourceCfg &s)
{
    QJsonObject o;
    o["id"] = s.id;
    o["type"] = s.type;
    o["url"] = s.url;
    o["note"] = s.note;
    QJsonArray feat;
    for (const QString &f : s.features) {
        if (!f.trimmed().isEmpty())
            feat.append(f.trimmed());
    }
    o["features"] = feat;
    o["width"] = s.width;
    o["height"] = s.height;
    o["fps"] = s.fps;
    o["inputFormat"] = s.inputFormat;
    o["loop"] = s.loop;
    o["hardwareDecode"] = s.hardwareDecode;
    o["timeoutMs"] = s.timeoutMs;
    o["reconnectMs"] = s.reconnectMs;
    return o;
}

static QJsonArray sourcesArray(const QJsonObject &root)
{
    return root["video"].toObject()["sources"].toArray();
}

static QJsonArray gbStreamsArray(const QJsonObject &root)
{
    const QJsonArray top = root["streams"].toArray();
    if (!top.isEmpty())
        return top;
    return root["gb28181"].toObject()["streams"].toArray();
}

static void writeSourcesArray(QJsonObject &root, const QJsonArray &arr)
{
    QJsonObject video = root["video"].toObject();
    video["sources"] = arr;
    root["video"] = video;
}

static QJsonObject videoModelsObject(const QJsonObject &root)
{
    return root["video"].toObject()["models"].toObject();
}

static QStringList parseAlarmClasses(const QJsonValue &v)
{
    QStringList raw;
    if (v.isArray()) {
        for (const QJsonValue &e : v.toArray())
            raw << e.toString();
    } else {
        raw = v.toString().split(QLatin1Char(','), QString::SkipEmptyParts);
    }
    QStringList out;
    for (const QString &s : raw) {
        const QString t = s.trimmed();
        if (!t.isEmpty() && !out.contains(t))
            out << t;
    }
    return out;
}

static VideoModelParam parseModelParam(const QJsonObject &models, const QString &libId)
{
    const QJsonObject o = models[libId].toObject();
    VideoModelParam p;
    p.alarmClasses = parseAlarmClasses(o[QStringLiteral("alarm_class")]);
    p.label = o["label"].toString().trimmed();
    p.note = o["note"].toString();
    // 必须先判键：QJsonValue 缺键时 toDouble() 返回 0.0，而 0.0 在阈值上是"看得见的合法值"，
    // 不判就会把"未配置"和"手滑写成 0"混成一件事（后者会让 NPU 后处理的预筛彻底失效）。
    if (o.contains(QStringLiteral("conf_threshold")))
        p.confThreshold = static_cast<float>(o["conf_threshold"].toDouble(-1.0));
    return p;
}

static void patchModelParamField(QJsonObject &root, const QString &libId,
                                 const QString &key, const QString &val)
{
    if (libId.trimmed().isEmpty())
        return;
    QJsonObject video = root["video"].toObject();
    QJsonObject models = video["models"].toObject();
    QJsonObject o = models[libId].toObject();
    o[key] = val;
    models[libId] = o;
    video["models"] = models;
    root["video"] = video;
}

static void patchModelParamNumber(QJsonObject &root, const QString &libId,
                                  const QString &key, qreal val)
{
    if (libId.trimmed().isEmpty())
        return;
    QJsonObject video = root["video"].toObject();
    QJsonObject models = video["models"].toObject();
    QJsonObject o = models[libId].toObject();
    o[key] = val;
    models[libId] = o;
    video["models"] = models;
    root["video"] = video;
}

static void eraseModelParamField(QJsonObject &root, const QString &libId, const QString &key)
{
    if (libId.trimmed().isEmpty())
        return;
    QJsonObject video = root["video"].toObject();
    QJsonObject models = video["models"].toObject();
    QJsonObject o = models[libId].toObject();
    if (!o.contains(key))
        return;                       // 缺键时不建条目
    o.remove(key);
    models[libId] = o;
    video["models"] = models;
    root["video"] = video;
}

static QString builtinTaskDefaultModel(const QString &taskId)
{
    if (taskId=="fence_depth") return QStringLiteral("yolo26n-depth");
    if (taskId=="fence_person") return QStringLiteral("yolo11n-ppe");
    if (taskId == QLatin1String("ppe")) return QStringLiteral("yolo11n-ppe");
    if (taskId == QLatin1String("smoking")) return QStringLiteral("yolo11n-cigarette");
    if (taskId == QLatin1String("fire")) return QStringLiteral("yolo11n-fire");
    if (taskId == QLatin1String("ladder_guard")) return QStringLiteral("yolo11n-ladder");
    if (taskId == QLatin1String("fire_guard")) return QStringLiteral("yolo11n-fire");
    return QString();
}

static QStringList builtinTaskDefaultAlarmClasses(const QString &taskId)
{
    if (taskId == QLatin1String("ppe")) return {QStringLiteral("un_helmet")};
    if (taskId == QLatin1String("smoking")) return {QStringLiteral("cigarette")};
    if (taskId == QLatin1String("fire")) return {QStringLiteral("fire"), QStringLiteral("smoke")};
    return {};
}

static QJsonObject tasksObject(const QJsonObject &root)
{
    return root[QStringLiteral("video")].toObject()[QStringLiteral("tasks")].toObject();
}

static QJsonObject recordingSection(const QJsonObject &root)
{
    return root["recording"].toObject();
}

static QJsonObject alarmUplinkSection(const QJsonObject &root)
{
    return root["alarm_uplink"].toObject();
}

static QJsonObject padServerSection(const QJsonObject &root)
{
    return root["pad_server"].toObject();
}

static QJsonObject qrLoginSection(const QJsonObject &root)
{
    return root["qr_login"].toObject();
}

static QJsonObject padHttpSection(const QJsonObject &root)
{
    return root["pad_http"].toObject();
}

static QJsonObject padRtspSection(const QJsonObject &root)
{
    return root["pad_rtsp"].toObject();
}

static QJsonObject alarmSection(const QJsonObject &root)
{
    return root["alarm"].toObject();
}

static double readAlarmTrackNumber(const QJsonObject &root, const char *key,
                                   double def, double hi)
{
    const QJsonObject track = alarmSection(root)["track"].toObject();
    if (!track.contains(QLatin1String(key))) return def;
    const double v = track.value(QLatin1String(key)).toDouble(def);
    if (!(v > 0.0) || v > hi) {
        qWarning() << "[ConfigManager] alarm.track." << key << "=" << v
                   << "非法（应在 0~" << hi << "]，回落默认" << def;
        return def;
    }
    return v;
}

#endif // CONFIGMANAGER_P_H
