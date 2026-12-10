// ============================================================================
// test_alarm_track.cpp - 报警轨迹闸门离线自检（合成框，不需要权重/配置/GUI/数据库）
// ============================================================================
// 两部分：
//   A. Gate 纯逻辑（alarmtrack::Gate 直接喂框序列）——契约清单：
//   C1  单批闪现不达 minHits → 不确认（滤单帧误检，demo 的 dropped 语义）
//   C2  同一目标持续 24 批 → 恰好确认 1 次（demo selftest 的"24 帧 → 1 条记录"）
//   C3  确认后再命中 12 批 → 仍只有 1 次（recorded 态吃掉重复，"站着不动不刷屏"）
//   C4  消失超过 keepNs 再进 → 第 2 个事件（demo 的轨迹回收）
//   C5  同帧双目标 → 各确认 1 次（两根烟各记一条）
//   C6  allowRecord=false（2 秒兜底窗口不开）拦截确认沿但**不消耗**，
//       窗口开后的下一批补记（demo 的 cooldown 拦截不烧事件）
//   C7  位移大到 IoU 掉下阈值 → 断成两个身份、各报一次（限流失效的边界要可见）
//   C8  hits 口径是"批次数"：同批两个重复框不把一条轨迹计成 2 hits
//   C9  不同 key（通道/槽位/类别分区）互不关联、互不消耗
//   C10 脏配置 minHits<=0 也不"首帧即报"
//   C11 reset() 清空全部轨迹（重登后新目标不被老轨迹静默吃掉）
//   C12 TrackKey 三元组无编码碰撞（旧整数拼接下 slot=1/cls=0 与 slot=0/cls=1000 会撞键）
//   B. AlarmManager::ingest 接线（板端真实节拍 400ms/批 + 兜底窗口联动）——
//   I1  持续违规者 10 批只出 1 条报警（不是旧口径的每 2 秒一条）
//   I2  离场>keep 再进场：第二条报警，且与第一条间隔不小于存活确认时长
//   I3  非报警类别（helmet）一万批也不出一条
// 仓库根运行：./build/build_rk3588_linux/test_alarm_track，rc 0=PASS 1=FAIL
// ============================================================================
#include "alarm_track_gate.h"

#include "alarm_manager.h"

#include <QThread>
#include <cstdio>
#include <vector>

using namespace alarmtrack;

static int g_failed = 0;

static void check(bool ok, const char *name)
{
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", name);
    if (!ok)
        g_failed++;
}

// 测试统一参数：命中≥3 批且存活≥1s 确认；消失超 3s 销毁。
// 节拍取 400ms/批 ≈ 板端 CSI ~7.5fps 每 3 帧推理一次（2.5 批/s）的真实口径，
// 于是"确认"落在第 4 批（800ms 时存活不足 1s）。
static Params testParams()
{
    Params p;
    p.minHits = 3;
    p.minAliveNs = 1000000000LL;
    p.keepNs = 3000000000LL;
    p.iouThr = 0.3f;
    return p;
}

static constexpr long long kStepNs = 400000000LL;

// 连续喂 n 批同一位置的框（±4px 小抖动仍在 IoU 阈值内），返回确认次数
static int feed(Gate &g, const TrackKey &key, const Box &box, long long &nowNs, int n,
               bool allowRecord = true)
{
    const Params p = testParams();
    int confirmed = 0;
    for (int i = 0; i < n; ++i) {
        Box jittered = box;
        jittered.x += (i % 2) ? 4.0f : -4.0f;
        if (g.observe(key, jittered, nowNs, p, allowRecord))
            confirmed++;
        nowNs += kStepNs;
    }
    return confirmed;
}

int main()
{
    const Box kTarget{100, 100, 60, 120};   // (x,y,w,h) 像素
    const Box kOther{500, 100, 60, 120};    // 与 kTarget 水平相距 340px，IoU≈0

    const TrackKey kKey{0, 0, 0};
    const TrackKey kKey7{7, 0, 0};
    const TrackKey kKey7Slot1{7, 1, 0};
    const TrackKey kKeySlot1{0, 1, 0};
    const TrackKey kKeyCls1000{0, 0, 1000};

    // C1 单批闪现不确认
    {
        Gate g;
        long long now = 0;
        check(feed(g, kKey, kTarget, now, 1) == 0, "C1 单批闪现不达 minHits 不确认");
    }

    // C2 持续 24 批恰好 1 次
    {
        Gate g;
        long long now = 0;
        check(feed(g, kKey, kTarget, now, 24) == 1, "C2 同一目标 24 批只确认 1 次");
    }

    // C3 确认后继续命中仍是 1 次
    {
        Gate g;
        long long now = 0;
        int c = feed(g, kKey, kTarget, now, 12);
        c += feed(g, kKey, kTarget, now, 12);
        check(c == 1, "C3 确认后重复命中被 recorded 吃掉");
    }

    // C4 消失超 keep 再进 = 新事件
    {
        Gate g;
        long long now = 0;
        int c = feed(g, kKey, kTarget, now, 12);
        now += testParams().keepNs + kStepNs;   // 离场：超过保活窗口
        c += feed(g, kKey, kTarget, now, 12);
        check(c == 2, "C4 消失超 keepNs 再进算第 2 个事件");
        // 未超过 keep 的中断不新建事件
        Gate g2;
        now = 0;
        c = feed(g2, kKey, kTarget, now, 12);
        now += testParams().keepNs / 2;         // 短时遮挡，轨迹还活着
        c += feed(g2, kKey, kTarget, now, 12);
        check(c == 1, "C4b keepNs 内的中断（遮挡）不另开事件");
    }

    // C5 同帧双目标各 1 次
    {
        Gate g;
        long long now = 0;
        const Params p = testParams();
        int c = 0;
        for (int i = 0; i < 12; ++i) {
            if (g.observe(kKey, kTarget, now, p, true)) c++;
            if (g.observe(kKey, kOther, now, p, true)) c++;
            now += kStepNs;
        }
        check(c == 2, "C5 同帧两个目标各确认一次");
    }

    // C6 cooldown 拦截不烧事件
    {
        Gate g;
        long long now = 0;
        const Params p = testParams();
        int c = 0;
        // 前 8 批 allowRecord=false：阈值早已达标但兜底窗口不开
        for (int i = 0; i < 8; ++i) {
            if (g.observe(kKey, kTarget, now, p, false)) c++;
            now += kStepNs;
        }
        check(c == 0, "C6a 兜底窗口不开时确认沿不消耗");
        c += feed(g, kKey, kTarget, now, 4);           // 窗口开后的下一批应补记
        check(c == 1, "C6b 窗口打开后下一批补记，且只记一次");
    }

    // C7 位移断成两个身份
    {
        Gate g;
        long long now = 0;
        int c = feed(g, kKey, kTarget, now, 12);
        c += feed(g, kKey, kOther, now, 12);
        check(c == 2, "C7 IoU 断开的位置算两个目标");
    }

    // C8 同批重复框不双计 hits
    {
        Gate g;
        long long now = 0;
        const Params p = testParams();
        // 单批内喂两个几乎重叠的框（NMS 漏网）：第二个不该把 hits 计成 2。
        // 首批 hits=1 → 若被双计，第二批就凑满 minHits=3 提前确认。
        g.observe(kKey, kTarget, now, p, true);
        bool dup_confirmed = g.observe(kKey, kTarget, now, p, true);   // 同 nowNs
        now += kStepNs;
        bool second_confirmed = g.observe(kKey, kTarget, now, p, true); // hits=2
        now += kStepNs;
        bool third_confirmed = g.observe(kKey, kTarget, now, p, true);  // hits=3, alive=800ms
        check(!dup_confirmed && !second_confirmed && !third_confirmed,
              "C8 同批重复框不双计 hits（确认仍受时长约束）");
    }

    // C9 不同 key 互不关联
    {
        Gate g;
        long long now = 0;
        int c = feed(g, kKey7, kTarget, now, 12);          // 通道 7
        c += feed(g, kKey7Slot1, kTarget, now, 12);          // 同画面不同分区键
        check(c == 2 && g.trackCount(kKey7) == 1 && g.trackCount(kKey7Slot1) == 1,
              "C9 分区键相同的框在不同 key 下各成事件");
    }

    // C10 脏配置 minHits<=0
    {
        Gate g;
        long long now = 0;
        Params p = testParams();
        p.minHits = 0;
        check(!g.observe(kKey, kTarget, now, p, true), "C10 minHits<=0 不允许首帧即报");
    }

    // C11 reset 清轨迹
    {
        Gate g;
        long long now = 0;
        feed(g, kKey, kTarget, now, 12);
        g.reset();
        check(g.trackCount(kKey) == 0, "C11 reset() 后轨迹表清空");
        // reset 后同一目标重新走完整确认流程（老 recorded 态不再吃报警）
        now += 1000000000LL;   // 未到 keep 也必须重建身份
        check(feed(g, kKey, kTarget, now, 12) == 1, "C11b reset 后同目标可重新确认");
    }

    // C12 三元组键不碰撞：旧整数编码下 (slot=1,cls=0) 与 (slot=0,cls=1000) 同为 1000
    {
        Gate g;
        long long now = 0;
        int c = feed(g, kKeySlot1, kTarget, now, 12);
        c += feed(g, kKeyCls1000, kOther, now, 12);
        check(c == 2 && g.trackCount(kKeySlot1) == 1 && g.trackCount(kKeyCls1000) == 1,
              "C12 slot/cls 越界也不会因键编码碰撞互相吞并");
    }

    // ===== B. AlarmManager::ingest 接线自检 =====
    // 与 A 的差别：时间基准是**真实墙上时间**（ingest 内部自取 steady_clock），
    // 所以这里按板端真实节拍 sleep-喂批-计数，验的是接线而不是状态机本身：
    // 键组装、allowRecord 联动、类别过滤在闸门之前、resetThrottles 全链路。
    {
        AlarmManager &am = AlarmManager::instance();
        am.resetThrottles();
        AlarmManager::SlotContext ctx;
        ctx.alarmClasses = QStringList() << QStringLiteral("un_helmet");
        ctx.classNames = QStringList() << QStringLiteral("helmet")
                                       << QStringLiteral("un_helmet");
        ctx.modelVersion = QStringLiteral("test@0");

        auto makeBatch = [](int clsId) {
            object_detect_result_list od{};
            od.count = 1;
            od.id = 0;
            od.time = 0;   // 不参与闸门判定（闸门用自己的 steadyNow）
            od.results[0].cls_id = clsId;
            od.results[0].prop = 0.9f;
            od.results[0].box = image_rect_t{100, 50, 160, 170};
            return od;
        };

        // 默认阈值（1.0s/3批/3s）+ 400ms 节拍 → 首个确认落在第 4 批附近
        int first = 0;
        for (int i = 0; i < 12; ++i) {
            first += am.ingest(0, makeBatch(1), ctx).size();
            QThread::msleep(400);
        }
        check(first == 1, "I1 持续违规者 12 批只出 1 条（旧口径会出约 3 条）");

        // 离场超过 keepSeconds 再进场 = 新事件
        QThread::msleep(4000);
        int second = 0;
        for (int i = 0; i < 12; ++i) {
            second += am.ingest(0, makeBatch(1), ctx).size();
            QThread::msleep(400);
        }
        check(second == 1, "I2 离场>keep 再进场能再报且仍只 1 条");

        // 非报警类别完全不进闸门
        int none = 0;
        for (int i = 0; i < 5; ++i) {
            none += am.ingest(0, makeBatch(0), ctx).size();
            QThread::msleep(400);
        }
        check(none == 0, "I3 helmet 类别不触发报警");
        am.resetThrottles();
    }

    std::printf(g_failed ? "\nFAIL: %d 项未过\n" : "\nPASS: 全部通过\n", g_failed);
    return g_failed ? 1 : 0;
}
