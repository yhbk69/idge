#include "construction_session.h"
// ============================================================================
// test_pad_ws_server.cpp — Pad 接口 v1 的 WS 服务端线上自检（loopback，单进程）
// ----------------------------------------------------------------------------
// 起真 PadWsServer 在 127.0.0.1 的一个临时口上，用真 QWebSocket 连进来按 §3 的消息面走一遍。
// 不用 Qt5::Test（板端没装），收发节奏靠"等到第 N 帧或超时"的事件循环判据。
//
// 为什么值得单独钉：§12.1 的十条验收全是"对端行为"，纸面实现最容易在这儿翻车——
//   · 未知 type 崩掉 = 现场一个对端版本差就把整机搞挂；
//   · sync_result 省略 alarms 键（而不是给 []）会让 Pad 保留旧缓存、看起来"补漏成功"；
//   · Origin 不判 = 局域网里任何网页的 JS 都能连进来收报警、按 taskId 拉历史。
//
// 覆盖契约（2026-11-25 起按 edge-pad-v1.md 2026-11-04 版：**无 hello 握手**）：
//   1) 端口占用/重复 start 的幂等（第二次 start 直接 true，不把已连的 Pad 踢掉）
//   2) ping → pong，pong 带 type/ts/code/message（§3.2 服务端消息必须带 code，P3-1 修正）
//   3) sync_request（带 taskId）→ **恰好一个** sync_result，含 alarms:[] 与 cursor 两个键
//   4) sync_result 的 alarms 是数组而不是缺键（缺键对端=保留旧缓存）
//   5) 数据库未初始化时不崩、返回空数组 + 回显请求游标
//   6) 未知 type → error 2001（code/message 在信封层，data.detail 带上那个 type）
//   7) alarm_ack **不回复**（用"紧接着的 ping 的 pong 是下一帧"来证明中间没有插话）
//   8) AlarmManager 发 alarmGenerated → 连接上收到 type=alarm 的完整快照
//   9) 没有媒体底址时 alarm 顶层 evidenceSnapshotUrl 是空串（键按 §13.2.1 必填，但不臆造地址）
//  10) 旧客户端发 hello → 按未知 type 回 error 2001，**不关连接**，同一条连接后续消息照常
//      （edge-pad-v1.md 2026-11-04 删除 hello/hello_ack；审计 P2-6 把残留实装摘掉）
//  11) sync_request 的 taskId 为空 → error 2001，不再返回所有计划的报警（P3-3，§13.1.5 必填）
//  12) Origin 白名单：http(s):// 的浏览器页被拒（连不上、不计入 clients_），
//      空 Origin 与 android-app://* 放行（P2-3）
//  13) 确认/误报 → 立刻推一帧 alarm_update，带 alarmId/status/readAt/updatedAt
//      （P1-1：以前 pushAlarmUpdate 零调用方，Pad 那条只能等重连才拉平）
//  14) 片段落盘 → **只推 alarm_update**（不再是重发整条 alarm）：有底址时带 clipUrl，
//      没底址时缺键而不是 null（2026-11-05 现场流程）
//
// 仓库根运行：./build/build_rk3588_linux/test_pad_ws_server，rc 0=PASS 1=FAIL
// ============================================================================

#include "pad_ws_server.h"
#include "pad_wire.h"      // 出站信封组装口径与线上帧一致，改动前先对照
#include "alarm_manager.h"
#include "database_manager.h"
#include "alarm_dao.h"

#include <QCoreApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QHostAddress>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStringList>
#include <QTemporaryDir>
#include <QTimer>
#include <QWebSocket>

#include <iostream>
#include <stdexcept>

namespace {

void check(bool ok, const char *message)
{
    if (!ok) {
        throw std::runtime_error(message);
    }
}

/// 收到的帧（按到达顺序），以及"再等 N 毫秒看有没有新帧"的能力
// 继承 QObject 只是为了给 connect 一个 context 对象（socket 断开后回调不再打到这块栈上）
class Recorder : public QObject
{
public:
    explicit Recorder(QWebSocket *socket) : QObject(nullptr), socket_(socket)
    {
        connect(socket_, &QWebSocket::textMessageReceived, this,
                         [this](const QString &text) {
                             frames_.append(text);
                             if (waitLoop_) {
                                 waitLoop_->quit();
                             }
                         });
    }

    /// 阻塞到至少拿到 want 帧，或超时；返回拿到的帧数
    int waitFor(int want, int timeoutMs = 2000)
    {
        QElapsedTimer clock;
        clock.start();
        while (frames_.size() < want && clock.elapsed() < timeoutMs) {
            QEventLoop loop;
            waitLoop_ = &loop;
            QTimer::singleShot(50, &loop, &QEventLoop::quit);
            loop.exec();
            waitLoop_ = nullptr;
        }
        return frames_.size();
    }

    /// 已经拿到的帧数（配合 waitFor 判断"这条之后不该再有"）
    int count() const { return frames_.size(); }

    QJsonObject at(int index) const
    {
        return QJsonDocument::fromJson(frames_.at(index).toUtf8()).object();
    }

    /// 找最近一帧指定 type 的消息；没有则返回空对象
    QJsonObject lastOfType(const QString &type) const
    {
        for (int i = frames_.size() - 1; i >= 0; --i) {
            const QJsonObject env = at(i);
            if (env.value(QLatin1String("type")).toString() == type) {
                return env;
            }
        }
        return QJsonObject();
    }

    /// 把已收到的帧数清零式地"往后推"：只记游标，不改历史
    int mark() const { return frames_.size(); }

private:
    QWebSocket *socket_;
    QStringList frames_;
    QEventLoop *waitLoop_ = nullptr;
};

QString sendJson(QWebSocket *socket, const QJsonObject &env)
{
    const QByteArray frame = QJsonDocument(env).toJson(QJsonDocument::Compact);
    const qint64 written = socket->sendTextMessage(QString::fromUtf8(frame));
    return written > 0 ? QString() : QStringLiteral("发送失败（未连接或对端不可写）");
}

QJsonObject envelopeOf(const QString &type, const QJsonObject &data)
{
    QJsonObject env;
    env.insert(QStringLiteral("type"), type);
    env.insert(QStringLiteral("ts"), QStringLiteral("2026-11-02T23:47:20+08:00"));
    if (!data.isEmpty()) {
        env.insert(QStringLiteral("data"), data);
    }
    return env;
}

/// 连上本机服务端；port 由调用方给。
/// origin 参数默认**空串**：P2-3 之后服务端只放行空 Origin 与 android-app://*，
/// 而原生 App（OkHttp 这类）本来就不发 Origin，所以"正常客户端"就是空 Origin。
/// 以前这里写的是任意串 "idge-pad-probe"，那正是"任何来源都收"的现场证据。
/// 尝试连接并等它进入 ConnectedState；**不成功返回 nullptr，不抛**。
/// P2-3 之后"被白名单拒掉"的正常表现就是服务端回 403、客户端直接落到 Unconnected，
/// 所以断言拒绝必须能区分"没连上"和"连不上=测试环境坏了"这两件事——交给调用方判。
QWebSocket *tryConnectTo(quint16 port, const QString &origin)
{
    QWebSocket *socket = new QWebSocket(origin, QWebSocketProtocol::VersionLatest);
    socket->open(QUrl(QStringLiteral("ws://127.0.0.1:%1/").arg(port)));
    QElapsedTimer clock;
    clock.start();
    while (socket->state() != QAbstractSocket::ConnectedState
           && socket->state() != QAbstractSocket::UnconnectedState && clock.elapsed() < 2000) {
        QCoreApplication::processEvents();
    }
    if (socket->state() != QAbstractSocket::ConnectedState) {
        socket->deleteLater();
        return nullptr;
    }
    return socket;
}

/// 正常客户端口径：origin 默认**空串**。
/// 原生 App（OkHttp 那类）本来就不发 Origin，所以"合法对端"就是空 Origin；
/// 以前这里写的是任意串 "idge-pad-probe"，那恰好是"任何来源都收"的现场证据。
QWebSocket *connectTo(quint16 port, const QString &origin = QString())
{
    QWebSocket *socket = tryConnectTo(port, origin);
    if (!socket) {
        throw std::runtime_error("连不上本机 Pad 服务端");
    }
    return socket;
}

AlarmRecord makeRecord(const QString &id)
{
    AlarmRecord record;
    record.id = id;
    record.alarmType = QStringLiteral("detection");
    record.alarmLevel = 3;
    record.alarmTime = QStringLiteral("2026-11-02T17:30:00");
    record.channel = 0;
    record.clsId = 0;
    record.className = QStringLiteral("un_helmet");
    record.confidence = 0.91f;
    record.status = QStringLiteral("pending");
    record.createTime = record.alarmTime;
    record.updateTime = record.alarmTime;
    return record;
}

} // namespace

int main(int argc, char *argv[])
{
    QCoreApplication app(argc, argv);

try {
    const quint16 kPort = 18899;
    pad::ServerConfig cfg;
    cfg.port = kPort;
    cfg.path = QStringLiteral("/");
    cfg.deviceId = QStringLiteral("EDGE-TEST-01");
    cfg.syncLimit = 50;
    // mediaBaseUrl 故意留空：本机测试不依赖那台 http 文件服务，正好验证"没底址就不给地址"

    // ── 1：start 与重复 start ──────────────────────────────────────────────
    {
        QString err;
        check(pad::PadWsServer::instance().start(cfg, &err),
              qPrintable(QStringLiteral("服务端起不来：") + err));
        check(pad::PadWsServer::instance().running(), "running() 应为真");
        check(pad::PadWsServer::instance().port() == kPort, "port() 回实际绑定口");
        QString err2;
        check(pad::PadWsServer::instance().start(cfg, &err2), "重复 start 必须幂等返回 true");
        pad::ServerConfig bad;
        bad.port = 0;
        QString err3;
        check(!pad::PadWsServer::instance().start(bad, &err3), "端口 0 要判失败而不是默认乱起");
    }

    // ── 2/3/6/7/8/9：一条正常连接走完消息面（无握手，连上直接发）─────────────
    {
        QWebSocket *socket = connectTo(kPort);
        Recorder recorder(socket);

        // ping → pong
        check(sendJson(socket, envelopeOf(QStringLiteral("ping"), QJsonObject())).isEmpty(),
              "ping 发送失败");
        check(recorder.waitFor(1) >= 1, "2 秒内要回 pong");
        const QJsonObject pong = recorder.lastOfType(QStringLiteral("pong"));
        // P3-1（2026-11-03 修）：§3.2 要求服务端→Pad 的消息必须带 code/message，pong 不例外。
        // 这条以前钉的是"pong 不必塞 code"——那是把偏离钉成契约。
        check(pong.contains(QLatin1String("ts"))
                  && pong.value(QLatin1String("code")).toInt() == 0
                  && pong.value(QLatin1String("message")).toString() == QLatin1String("ok"),
              "pong 带 type/ts/code/message（§3.2 服务端消息必须带 code）");

        const int stateMark = recorder.mark();
        sendJson(socket, envelopeOf(QStringLiteral("session_sync"), {}));
        check(recorder.waitFor(stateMark + 1) == stateMark + 1, "session_sync reply");
        const auto state = recorder.lastOfType(QStringLiteral("session_state")).value("data").toObject();
        check(state.value("loggedIn") == QJsonValue(false) && state.value("stage").isNull()
              && state.value("qr").isNull(), "signed out session state");
        // sync_request：空游标 + 带 taskId（§13.1.5 必填；空 taskId 现在按 §2.6 判 2001）
        QJsonObject syncData;
        syncData.insert(QStringLiteral("lastAlarmId"), QJsonValue(QJsonValue::Null));
        syncData.insert(QStringLiteral("lastEventTime"), QJsonValue(QJsonValue::Null));
        syncData.insert(QStringLiteral("taskId"), QStringLiteral("SG-2026-11"));
        check(sendJson(socket, envelopeOf(QStringLiteral("sync_request"), syncData)).isEmpty(),
              "sync_request 发送失败");
        const int before = recorder.mark();
        check(recorder.waitFor(before + 1) >= before + 1,
              "每个 sync_request 必须回且只回一个 sync_result");
        const QJsonObject sync = recorder.lastOfType(QStringLiteral("sync_result"));
        const QJsonObject syncBody = sync.value(QLatin1String("data")).toObject();
        check(syncBody.contains(QLatin1String("alarms")) && syncBody.contains(QLatin1String("cursor")),
              "sync_result 要同时有 alarms 与 cursor 两个键");
        check(syncBody.value(QLatin1String("alarms")).isArray(),
              "alarms 必须是数组本身；缺键时 Pad 会保留旧缓存而不是清空");
        const QJsonObject cursor = syncBody.value(QLatin1String("cursor")).toObject();
        check(cursor.contains(QLatin1String("lastEventTime")),
              "cursor 里必须有 lastEventTime 这个键，哪怕值是 null");

        // 未知 type → error 2001
        check(sendJson(socket, envelopeOf(QStringLiteral("nonsense_type"), QJsonObject())).isEmpty(),
              "未知类型发送失败");
        const int afterUnknown = recorder.mark();
        check(recorder.waitFor(afterUnknown + 1) >= afterUnknown + 1, "未知 type 要回 error");
        const QJsonObject err = recorder.lastOfType(QStringLiteral("error"));
        check(err.value(QLatin1String("code")).toInt() == 2001,
              "未知消息类型的错误码是 2001（§2.4/§3.9）");
        check(err.value(QLatin1String("message")).toString().contains(QStringLiteral("未知")),
              "message 要能直接展示");
        check(err.value(QLatin1String("data")).toObject()
                  .value(QLatin1String("detail")).toString().contains(QStringLiteral("nonsense")),
              "data.detail 里带上那个 type，方便对端日志定位");

        // alarm_ack 不回复：先记下当前帧数，发 ack，再发 ping，
        // 断言"ack 之后紧接着的那一帧就是 pong"——中间若插了 ack 的回执，pong 会晚一帧
        QJsonObject ackData2;
        ackData2.insert(QStringLiteral("alarmId"), QStringLiteral("ALM-TEST-1"));
        ackData2.insert(QStringLiteral("receivedAt"), QStringLiteral("2026-11-02T23:47:26+08:00"));
        const int markBeforeAck = recorder.mark();
        check(sendJson(socket, envelopeOf(QStringLiteral("alarm_ack"), ackData2)).isEmpty(),
              "alarm_ack 发送失败");
        check(sendJson(socket, envelopeOf(QStringLiteral("ping"), QJsonObject())).isEmpty(),
              "紧随其后的 ping 发送失败");
        check(recorder.waitFor(markBeforeAck + 1) >= markBeforeAck + 1, "pong 要能收到");
        // ack 与 ping 之间只该多出**一帧**，那一帧必须是 pong：
        // 服务端若回执了 alarm_ack，这里就会看到两帧、或第一帧不是 pong。
        check(recorder.waitFor(recorder.count() + 1, 300) == markBeforeAck + 1,
              "alarm_ack 之后不该再有别的帧（§3.3：边缘设备不要回复 alarm_ack）");
        check(recorder.at(markBeforeAck).value(QLatin1String("type")).toString()
                  == QLatin1String("pong"),
              "ack 后面的第一帧就是 pong，说明中间没有插话");

        // 10/11：AlarmManager 产生报警 → 连接上收到 alarm 快照
        const int markBeforeAlarm = recorder.mark();
        AlarmManager::instance().storeAndNotify(QVector<AlarmRecord>{makeRecord(
            QStringLiteral("ALARM-PROBE-1"))});
        check(recorder.waitFor(markBeforeAlarm + 1) >= markBeforeAlarm + 1,
              "alarmGenerated 要转成一条 type=alarm 的推送");
        const QJsonObject push = recorder.lastOfType(QStringLiteral("alarm"));
        const QJsonObject pushData = push.value(QLatin1String("data")).toObject();
        check(pushData.value(QLatin1String("alarmId")).toString()
                  == QLatin1String("ALARM-PROBE-1"), "推送的 alarmId 对得上");
        check(pushData.value(QLatin1String("type")).toString() == QLatin1String("HELMET")
                  && pushData.value(QLatin1String("typeLabel")).toString()
                         == QStringLiteral("未戴安全帽"),
              "出站走的是那张类型表");
        check(pushData.value(QLatin1String("status")).toString() == QLatin1String("PENDING"),
              "pending → PENDING");
        check(pushData.value(QLatin1String("updatedAt")).toString().contains(QLatin1Char('+')),
              "updatedAt 带偏移");
        // §13.2.1：证据平铺在 alarm 顶层，必填键 evidenceSnapshotUrl 必须在；
        // 没有媒体底址时给空串（省略 = 必填缺失），也绝不拼一个对端取不到的地址。
        check(pushData.contains(QLatin1String("evidenceSnapshotUrl"))
                  && pushData.value(QLatin1String("evidenceSnapshotUrl")).toString().isEmpty(),
              "没有媒体底址时 evidenceSnapshotUrl 是空串（键在、地址不给）");
        check(!pushData.contains(QLatin1String("evidence")),
              "alarm 顶层不再有 evidence 对象（§13.2.1 末条）");
        check(pushData.contains(QLatin1String("taskId")),
              "taskId 键必须在（未登录时是空串，不是缺键）");

        socket->close();
        QCoreApplication::processEvents();
        QCoreApplication::processEvents();
    }

    // ── 10：旧客户端的 hello → 按未知 type 回 2001，且不关连接（审计 P2-6）────
    // edge-pad-v1.md（2026-11-04）删除了 hello/hello_ack：本机不再实装握手，
    // 收到 hello 与收到任何未知类型同判——回 error 2001、连接保留，其余消息面照常。
    {
        QWebSocket *socket = connectTo(kPort);
        Recorder recorder(socket);
        QJsonObject helloData;
        helloData.insert(QStringLiteral("deviceId"), QStringLiteral("Old Pad"));
        helloData.insert(QStringLiteral("token"), QString());
        helloData.insert(QStringLiteral("clientVersion"), QStringLiteral("1.0.0"));
        helloData.insert(QStringLiteral("protocolVersion"), 2);   // 旧版还会带版本，一律按未知处理
        check(sendJson(socket, envelopeOf(QStringLiteral("hello"), helloData)).isEmpty(),
              "hello 发送失败");
        check(recorder.waitFor(1) >= 1, "hello 要回一帧 error 2001");
        const QJsonObject err = recorder.lastOfType(QStringLiteral("error"));
        check(err.value(QLatin1String("code")).toInt() == 2001,
              "hello 按未知 type 判 2001（协议 2026-11-04 修订：不握手、不关闭）");
        check(socket->state() == QAbstractSocket::ConnectedState,
              "收到 hello 不该关连接（旧客户端还能用其余消息面）");
        // 同一条连接随后照常服务：ping → pong
        check(sendJson(socket, envelopeOf(QStringLiteral("ping"), QJsonObject())).isEmpty(),
              "hello 之后的 ping 发送失败");
        check(recorder.waitFor(2) >= 2, "hello 之后同一条连接要能正常收 pong");
        socket->close();
        QCoreApplication::processEvents();
    }

    // ── 11：sync_request 空 taskId → error 2001（P3-3）───────────────────────
    {
        QWebSocket *socket = connectTo(kPort);
        Recorder recorder(socket);
        QJsonObject syncData;
        syncData.insert(QStringLiteral("lastEventTime"), QJsonValue(QJsonValue::Null));
        syncData.insert(QStringLiteral("taskId"), QString());   // 没进施工计划页就是空
        check(sendJson(socket, envelopeOf(QStringLiteral("sync_request"), syncData)).isEmpty(),
              "空 taskId 的 sync_request 发送失败");
        check(recorder.waitFor(1) >= 1, "空 taskId 要回东西（不能静默不回，那是活锁）");
        const QJsonObject err = recorder.lastOfType(QStringLiteral("error"));
        check(err.value(QLatin1String("code")).toInt() == 2001
                  && err.value(QLatin1String("data")).toObject()
                         .value(QLatin1String("detail")).toString().contains(QStringLiteral("taskId")),
              "§13.1.5 的 taskId 必填：空值按 2001 拒，不再返回所有计划的报警");
        check(recorder.count() == 1
                  && recorder.at(0).value(QLatin1String("type")).toString()
                         == QLatin1String("error"),
              "被拒的 sync_request 只能回那一帧 error，不得再发 sync_result");
        socket->close();
        QCoreApplication::processEvents();
    }

    // ── 15：Origin 白名单（P2-3）────────────────────────────────────────────
    {
        // 先把前几组关掉的连接排空再取基线：disconnected → clients_.removeAll 要等事件循环，
        // 立刻数会把"上一组的收尾时序"当成"这一组的行为"（本轮实测：进组时挂着 1 路，
        // 拒绝动作本身一个都没加进去）。
        QElapsedTimer drain;
        drain.start();
        while (pad::PadWsServer::instance().clientCount() > 0 && drain.elapsed() < 1000) {
            QCoreApplication::processEvents();
        }
        check(pad::PadWsServer::instance().clientCount() == 0, "基线：前序连接应已排空");

        check(tryConnectTo(kPort, QStringLiteral("http://192.168.1.50:8080")) == nullptr,
              "浏览器 Origin 的连接不该建立（§2.3 免鉴权 ≠ 免来源检查）");
        // Qt 5.12.8 实测：CORS 判据在 newConnection **之前**生效，被拒的连接根本不会
        // 进到 clients_，所以这里不需要额外的"死连接清理"逻辑。
        QCoreApplication::processEvents();
        check(pad::PadWsServer::instance().clientCount() == 0,
              "被拒的连接不得挂进 clients_（那会让日志里的连接数说谎）");

        // 反面对照一：原生 App 那种 android-app:// Origin 要放行
        QWebSocket *ok = tryConnectTo(kPort, QStringLiteral("android-app://com.example.pad"));
        check(ok != nullptr, "android-app:// 前缀应在白名单内");
        if (ok) {
            Recorder okRec(ok);
            check(sendJson(ok, envelopeOf(QStringLiteral("ping"), QJsonObject())).isEmpty(),
                  "放行的 Origin 要能发消息");
            check(okRec.waitFor(1) >= 1, "放行的 Origin 要正常服务");
            ok->close();
            QCoreApplication::processEvents();
        }

        // 反面对照二：不发 Origin（原生客户端的常态）也要放行——前面每一组都走的是这条路
        QWebSocket *blank = tryConnectTo(kPort, QString());
        check(blank != nullptr, "空 Origin 必须放行");
        if (blank) {
            blank->close();
            QCoreApplication::processEvents();
        }
    }

    // ── 16：确认 / 误报 → 立刻推 alarm_update（P1-1）─────────────────────────
    {
        QWebSocket *socket = connectTo(kPort);
        Recorder recorder(socket);

        // 前置：先造一条报警（没接库也能跑——内存窗口里就取得到完整记录）
        AlarmManager::instance().storeAndNotify(
            QVector<AlarmRecord>{makeRecord(QStringLiteral("ALARM-ACK-1"))});
        const int markGen = recorder.mark();
        check(recorder.waitFor(markGen + 1) >= markGen + 1, "前置：要先收到那条 alarm 快照");

        check(AlarmManager::instance().acknowledgeAlarmById(QStringLiteral("ALARM-ACK-1")),
              "确认操作本身要返回成功");
        const int markAfterAck = recorder.mark();
        check(recorder.waitFor(markAfterAck + 1) >= markAfterAck + 1,
              "确认之后必须收到一帧 alarm_update（§3.7；这条以前是死代码，报告 P1-1）");
        const QJsonObject updData =
            recorder.lastOfType(QStringLiteral("alarm_update")).value(QLatin1String("data")).toObject();
        check(updData.value(QLatin1String("alarmId")).toString() == QLatin1String("ALARM-ACK-1"),
              "alarm_update 的 alarmId 要对得上（对端按它就地合并）");
        // 口径（wireStatus，与 test_pad_wire 契约 4 同一套）：本机 `rectified` 是
        // "已确认/已读"，**不等于** v1 的 DISPOSED（已处置），所以 status 仍是 PENDING，
        // 变化的只有 readAt。这里故意钉住这点：把它"修成"RECTIFIED 就是替处置表单抢跑，
        // 而处置那条路要等 roadmap P1-3 与 A7 的照片列。
        check(updData.value(QLatin1String("status")).toString() == QLatin1String("PENDING"),
              "确认只推进 readAt，status 不因 rectified 变成处置态");
        const QString readAt = updData.value(QLatin1String("readAt")).toString();
        check(!readAt.isEmpty() && readAt.contains(QLatin1Char('+')),
              "readAt 要补出来（本机没有 read_time，按 update_time 兜底）并带时区偏移");
        check(updData.value(QLatin1String("updatedAt")).toString().contains(QLatin1Char('+')),
              "updatedAt 必填且带偏移，否则对端按旧值合并会把这条更新吞掉");

        // 误报走同一条信号链
        check(AlarmManager::instance().markAsFalsePositiveById(QStringLiteral("ALARM-ACK-1")),
              "标误报要返回成功");
        const int markAfterFalse = recorder.mark();
        check(recorder.waitFor(markAfterFalse + 1) >= markAfterFalse + 1, "标误报也要推 alarm_update");
        check(recorder.lastOfType(QStringLiteral("alarm_update")).value(QLatin1String("data")).toObject()
                  .value(QLatin1String("status")).toString() == QLatin1String("FALSE_ALARM"),
              "false_alarm → FALSE_ALARM");

        socket->close();
        QCoreApplication::processEvents();
    }

    // ── 17：片段落盘 → 只推 alarm_update（带 clipUrl），不再重发整条 alarm ────
    // 2026-11-05 现场流程：报警当刻先发 alarm（信息+图片），视频写完后用 alarm_update 补视频。
    {
        // 这条分支要从库里重读（updatedAt 只被 updateVideoPath 推过），先起一个临时库。
        // 必须走 AlarmManager::initDatabase()：AlarmManager 自己缓存 dbInitialized_，
        // 只调 DatabaseManager::initialize() 的话它仍认为"没库"，attach 直接返回、不推帧。
        // static：让库活到进程结束——storeAndNotify 是**异步入库**（AlarmDbWriter 线程），
        // 块一结束就删目录会让后台那条写入失败（日志 "unable to open database file"）。
        static QTemporaryDir dbDir;
        check(dbDir.isValid(), "临时库目录建不出来");
        check(AlarmManager::instance().initDatabase(dbDir.path() + QStringLiteral("/ws_clip.db")),
              "临时报警库初始化失败");

        {
            QWebSocket *socket = connectTo(kPort);
            Recorder recorder(socket);
            auto &server = pad::PadWsServer::instance();
            auto &sessionState = session::ConstructionSession::instance();
            session::ConstructionInfo info;
            info.taskId = "ui-test";
            info.personId = "operator";
            info.personName = "test";
            sessionState.startLogin(info);
            QStringList seen;
            auto connection = QObject::connect(&server, &pad::PadWsServer::stageChanged,
                socket, [&](const QString &stage) { seen << stage; });
            const int mark = recorder.mark();
            server.announceLogin("EDGE");
            check(recorder.waitFor(mark + 1) == mark + 1 && seen == QStringList{"PRE_WORK"},
                  "login initializes workflow UI");
            server.stageAllowed = [](const QString &, const QString &) { return true; };
            check(!server.changeStage(info.taskId, "POST_WORK", "EDGE") &&
                  !server.changeStage(info.taskId, "CHECKOUT", "PAD"), "cannot skip monitoring");
            server.countInProgress = true;
            check(!server.changeStage(info.taskId, "MONITORING", "PAD"), "count in progress");
            server.countInProgress = false;
            check(!server.changeStage("other", "MONITORING", "EDGE") &&
                  !server.changeStage(info.taskId, "CHECKED_OUT", "PAD"), "reject invalid transitions");
            sendJson(socket, envelopeOf("workflow_stage", {{"taskId",info.taskId},
                {"stage","MONITORING"},{"source","PAD"},{"updatedAt",QDateTime::currentDateTime().toString(Qt::ISODate)}}));
            check(recorder.waitFor(mark + 2) == mark + 2 &&
                  seen == QStringList{"PRE_WORK","MONITORING"}, "Pad updates workflow UI");
            check(server.changeStage(info.taskId, "POST_WORK", "EDGE") &&
                  recorder.waitFor(mark + 3) == mark + 3 &&
                  recorder.lastOfType("workflow_stage").value("data").toObject().value("source") == "EDGE",
                  "edge broadcasts post-work");
            check(server.changeStage(info.taskId,"MONITORING","EDGE") &&
                  server.changeStage(info.taskId,"PRE_WORK","PAD") &&
                  server.changeStage(info.taskId,"MONITORING","EDGE") &&
                  server.changeStage(info.taskId,"POST_WORK","EDGE") &&
                  recorder.waitFor(mark + 7) == mark + 7, "return to recount before first AFTER");
            AlarmDAO dao;
            auto fixture = makeRecord("checkout-test");
            fixture.taskId = info.taskId;
            check(dao.insertAlarm(fixture) == 1, "insert pending alarm");
            server.stageAllowed = [&](const QString &, const QString &stage) {
                return stage != "PRE_WORK";
            };
            check(server.changeStage(info.taskId, "CHECKOUT", "EDGE"), "pending permits review only");
            sendJson(socket, envelopeOf("workflow_stage", {{"taskId",info.taskId},
                {"stage","CHECKOUT"},{"source","PAD"}}));
            check(recorder.waitFor(mark + 9) == mark + 9, "review echo to Pad");
            const auto review = recorder.lastOfType("workflow_stage").value("data").toObject();
            check(review.value("stage") == "CHECKOUT" && review.value("source") == "PAD"
                  && seen.size() == 8, "pending permits Pad review without ending session");
            check(server.changeStage(info.taskId,"MONITORING","PAD") &&
                  !server.changeStage(info.taskId,"PRE_WORK","EDGE") &&
                  !server.changeStage(info.taskId,"PRE_WORK","PAD"), "return for alarms, no recount");
            fixture.status = "rectified";
            check(dao.insertAlarms({fixture}) == 1, "acknowledge alarm");
            check(server.changeStage(info.taskId,"POST_WORK","EDGE") &&
                  server.changeStage(info.taskId,"CHECKOUT","PAD"), "acknowledged alarms visible in review");
            fixture.status = "disposed";
            check(dao.insertAlarms({fixture}) == 1, "dispose alarm");
            check(server.changeStage(info.taskId,"CHECKOUT","PAD") &&
                  server.changeStage(info.taskId,"MONITORING","EDGE") &&
                  recorder.waitFor(mark + 14) == mark + 14 && seen.last() == "MONITORING",
                  "review after disposal and return to monitor");
            QObject::disconnect(connection);
            server.stageAllowed = {};
            sessionState.logout();
            socket->close();
            QCoreApplication::processEvents();
        }
        QWebSocket *socket = connectTo(kPort);
        Recorder recorder(socket);

        // 负例：没配媒体底址 → clipUrl **整个键不出现**（不能是 null，null 会清掉对端已拿到的视频）
        const AlarmRecord clipRec = makeRecord(QStringLiteral("ALARM-CLIP-1"));
        {
            // 报警入库是异步的（AlarmDbWriter），而片段回调会立刻按 id 去库里读；
            // 这里同步补一行，等价于生产上"片段在报警 +2 秒后才到"的时序。
            AlarmDAO dao;
            check(dao.insertAlarms(QVector<AlarmRecord>{clipRec}) > 0, "前置：同步入库失败");
        }
        AlarmManager::instance().storeAndNotify(QVector<AlarmRecord>{clipRec});
        {
            AlarmDAO probe;
            check(!probe.queryById(QStringLiteral("ALARM-CLIP-1")).id.isEmpty(),
                  "前置：报警必须已经在库里（片段回调靠 queryById 取 updatedAt）");
        }
        const int markGen = recorder.mark();
        check(recorder.waitFor(markGen + 1) >= markGen + 1, "前置：先收到那条 alarm 快照");
        const int markClip = recorder.mark();
        AlarmManager::instance().attachVideoClip(
            {QStringLiteral("ALARM-CLIP-1")},
            QStringLiteral("/tmp/idge_clip_probe/ALARM-CLIP-1.h265"),
            QStringLiteral("/tmp/idge_clip_probe/ALARM-CLIP-1.mp4"));
        check(recorder.waitFor(markClip + 1) == markClip,
              "Unavailable clip must not produce an empty media update");
        socket->close();
        QCoreApplication::processEvents();

        // 正例：配了媒体底址 + 同名 mp4 真在盘上 → clipUrl 指到它
        QTemporaryDir mediaDir;
        check(mediaDir.isValid(), "临时媒体根建不出来");
        const QString rawPath = mediaDir.path() + QStringLiteral("/ALARM-CLIP-2.h265");
        {
            QFile mp4(mediaDir.path() + QStringLiteral("/ALARM-CLIP-2.mp4"));
            check(mp4.open(QIODevice::WriteOnly), "mp4 测试文件写不出来");
            mp4.write("x");
        }
        pad::PadWsServer::instance().stop();
        pad::ServerConfig withMedia = cfg;
        withMedia.mediaBaseUrl = QStringLiteral("http://127.0.0.1:18090");
        withMedia.mediaRootDir = mediaDir.path();
        QString mediaErr;
        check(pad::PadWsServer::instance().start(withMedia, &mediaErr),
              qPrintable(QStringLiteral("带媒体底址重启失败：") + mediaErr));

        socket = connectTo(kPort);
        Recorder recorder2(socket);
        const AlarmRecord clipRec2 = makeRecord(QStringLiteral("ALARM-CLIP-2"));
        {
            AlarmDAO dao;
            check(dao.insertAlarms(QVector<AlarmRecord>{clipRec2}) > 0, "正例：同步入库失败");
        }
        AlarmManager::instance().storeAndNotify(QVector<AlarmRecord>{clipRec2});
        const int markGen2 = recorder2.mark();
        check(recorder2.waitFor(markGen2 + 1) >= markGen2 + 1, "正例前置：先收到 alarm");
        const int markClip2 = recorder2.mark();
        AlarmManager::instance().attachVideoClip(
            {QStringLiteral("ALARM-CLIP-2")}, rawPath,
            mediaDir.path() + QStringLiteral("/ALARM-CLIP-2.mp4"));
        check(recorder2.waitFor(markClip2 + 1) >= markClip2 + 1, "正例：片段落盘后要推 update");
        const QJsonObject posFrame = recorder2.at(markClip2);
        const QJsonObject posData = posFrame.value(QLatin1String("data")).toObject();
        check(posFrame.value(QLatin1String("type")).toString() == QLatin1String("alarm_update"),
              "正例也是 alarm_update");
        check(!posData.contains("status") && !posData.contains("dispose"), "clip patch only");
        check(posData.value(QLatin1String("clipUrl")).toString()
                  == QStringLiteral("http://127.0.0.1:18090/ALARM-CLIP-2.mp4"),
              "clipUrl = 媒体底址 + root 内相对路径");
        check(posData.value(QLatin1String("updatedAt")).toString().contains(QLatin1Char('+')),
              "updatedAt 带偏移（对端按它判较新）");
        socket->close();
        QCoreApplication::processEvents();

        // 复位成原来的无底址配置，别影响后面的组
        pad::PadWsServer::instance().stop();
        QString resetErr;
        check(pad::PadWsServer::instance().start(cfg, &resetErr), "复位服务端失败");
    }

    // ── 服务端仍能接受新连接（上一条关闭没把服务搞挂）───────────────────────
    {
        QWebSocket *socket = connectTo(kPort);
        Recorder recorder(socket);
        check(sendJson(socket, envelopeOf(QStringLiteral("ping"), QJsonObject())).isEmpty(),
              "ping 发送失败");
        check(recorder.waitFor(1) >= 1, "关闭一条坏连接后服务端仍要正常服务");
        socket->close();
        QCoreApplication::processEvents();
    }

    // ── 连接数闸门（2026-12-08 审查 §2 高危：Pad WS 客户端数量原先无上限）─────────
    // 板端 Qt 5.12 没有 setMaxAllowedIncomingMessageSize（onNewConnection 里那条守卫
    // 是编译期跳过的），所以"连接数"是唯一还能立住的内存闸门：无上限时局域网任意主机
    // 挂几条不发的连接就能把板子推到 OOM，倒霉的是检测与落库。
    // 判据口径：已连着的 Pad 不受影响，超限的**新**连接要么连不上、要么被立即关掉。
    {
        pad::PadWsServer::instance().stop();
        pad::ServerConfig capped = cfg;
        capped.maxClients = 2;
        QString capErr;
        check(pad::PadWsServer::instance().start(capped, &capErr),
              qPrintable(QStringLiteral("限流配置重启失败：") + capErr));
        QWebSocket *first = connectTo(kPort);
        QWebSocket *second = connectTo(kPort);
        QCoreApplication::processEvents();
        check(pad::PadWsServer::instance().clientCount() == 2,
              qPrintable(QStringLiteral("两条正常连接都要登记（实为 %1）")
                             .arg(pad::PadWsServer::instance().clientCount())));

        QWebSocket *third = tryConnectTo(kPort, QString());
        const bool thirdHandshook = (third != nullptr);
        bool thirdServed = thirdHandshook;
        if (thirdHandshook) {
            QElapsedTimer gateClock;
            gateClock.start();
            while (third->state() == QAbstractSocket::ConnectedState && gateClock.elapsed() < 1500) {
                QCoreApplication::processEvents();
            }
            thirdServed = (third->state() == QAbstractSocket::ConnectedState);
            third->deleteLater();
        }
        check(!thirdServed, "超过 maxClients 的第三条连接不得进入服务（要么拒、要么被关掉）");
        check(pad::PadWsServer::instance().clientCount() <= 2, "登记数不得超过上限");
        if (thirdHandshook) {
            check(pad::PadWsServer::instance().rejectedClientCount() >= 1,
                  "被拒的新连接要留计数（否则现场看不到有人在扫这个口）");
        }
        // 已连着的两条不受影响：第一条还能正常收发
        Recorder survivor(first);
        check(sendJson(first, envelopeOf(QStringLiteral("ping"), QJsonObject())).isEmpty()
                  && survivor.waitFor(1) >= 1,
              "闸门只拒新连接，已登记的连接必须照常服务");
        first->close();
        second->close();
        QCoreApplication::processEvents();

        pad::PadWsServer::instance().stop();
        check(pad::PadWsServer::instance().start(cfg, &capErr), "复位服务端失败");
        pad::PadWsServer::instance().stop();
    }

    pad::PadWsServer::instance().stop();
    check(!pad::PadWsServer::instance().running(), "stop() 之后 running() 为假");
    // QWebSocketServer 可以关掉了再开（与 ZLM 那种进程级一次不同）
    QString reopenErr;
    check(pad::PadWsServer::instance().start(cfg, &reopenErr),
          qPrintable(QStringLiteral("stop 后应能再 start：") + reopenErr));
    pad::PadWsServer::instance().stop();

    std::cout << "pad ws server contracts passed: idempotent start / pong carries code+message "
                 "/ exactly one sync_result with alarms+cursor / error 2001 on unknown type "
                 "/ legacy hello -> 2001 without closing / alarm_ack gets no reply / "
                 "alarmGenerated broadcasts a full snapshot / no media base url means no "
                 "evidence url / empty taskId rejected with 2001 / origin allow-list "
                 "(browser rejected, empty + android-app accepted) / ack + false-positive "
                 "both push alarm_update / clip attach pushes update only\n";
    return 0;
} catch (const std::exception &e) {
    std::cerr << "FAIL: " << e.what() << '\n';
    pad::PadWsServer::instance().stop();
    return 1;
}
}
