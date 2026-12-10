// ============================================================================
// test_fire_guard.cpp - 动火监护规则引擎离线自检（合成框，不需要权重/配置/GUI）
// ============================================================================
// 契约清单：
//   C1  无明火 → 不产出任何 view（不激活）
//   C2  明火在场且人数达标 → WATCHING，不报警
//   C3  明火在场且人数不足 → 宽限前不报警，超过 grace 升 ALARM
//   C4  ALARM 只报一次：持续违规帧 enteredAlarm 不再置位
//   C5  人数连续达标 clearSec → 回到 WATCHING；中途掉人则重新计时
//   C6  明火短暂丢失（< lostSec）保留状态；超过 lostSec 回 IDLE
//   C7  minPersons 可配：门槛=3 时 2 人仍算不足
//   C8  多簇明火取面积最大者作为代表性框
// 仓库根运行：./build/build_rk3588_linux/test_fire_guard，rc 0=PASS 1=FAIL
// ============================================================================
#include "fire_guard.h"

#include <cstdio>
#include <vector>

using namespace fireguard;

static int g_failed = 0;

static void check(bool ok, const char *name)
{
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", name);
    if (!ok)
        g_failed++;
}

static Box B(float x1, float y1, float x2, float y2, float conf = 0.9f)
{
    return Box{x1, y1, x2, y2, conf};
}

int main()
{
    const Box fire = B(100, 100, 200, 200);

    // C1 无明火
    {
        Tracker t;
        const auto v = t.step({}, {B(0, 0, 10, 10), B(20, 0, 30, 10)}, 0.0);
        check(v.empty(), "C1 无明火不激活");
    }

    // C2 明火 + 2 人 = 合规
    {
        Tracker t;
        const auto v = t.step({fire}, {B(0, 0, 10, 10), B(20, 0, 30, 10)}, 0.0);
        check(v.size() == 1 && v[0].state == State::Watching && !v[0].enteredAlarm
                  && v[0].personCount == 2,
              "C2 明火+2人=WATCHING 不报警");
    }

    // C3 / C4 人数不足 → 宽限后告警，且只报一次
    {
        Tracker t;
        auto v = t.step({fire}, {B(0, 0, 10, 10)}, 0.0);
        check(v.size() == 1 && v[0].state == State::Watching && !v[0].enteredAlarm,
              "C3a 人数不足但未到宽限仍 WATCHING");
        v = t.step({fire}, {B(0, 0, 10, 10)}, 1.9);
        check(v.size() == 1 && v[0].state == State::Watching, "C3b 1.9s 仍未告警");
        v = t.step({fire}, {B(0, 0, 10, 10)}, 2.1);
        check(v.size() == 1 && v[0].state == State::Alarm && v[0].enteredAlarm,
              "C3c 超过宽限升 ALARM 并置 enteredAlarm");
        v = t.step({fire}, {B(0, 0, 10, 10)}, 3.0);
        check(v.size() == 1 && v[0].state == State::Alarm && !v[0].enteredAlarm,
              "C4 持续违规只报一次");
    }

    // C5 人数达标 clearSec 后消警；中途掉人重新计时
    {
        Tracker t;
        t.step({fire}, {B(0, 0, 10, 10)}, 0.0);
        t.step({fire}, {B(0, 0, 10, 10)}, 2.1);  // ALARM
        auto v = t.step({fire}, {B(0, 0, 10, 10), B(20, 0, 30, 10)}, 3.0);
        check(v[0].state == State::Alarm, "C5a 人数刚补齐不立即消警");
        v = t.step({fire}, {B(0, 0, 10, 10)}, 3.5);
        check(v[0].state == State::Alarm, "C5b 中途掉人使消警计时重来");
        t.step({fire}, {B(0, 0, 10, 10), B(20, 0, 30, 10)}, 4.0);
        v = t.step({fire}, {B(0, 0, 10, 10), B(20, 0, 30, 10)}, 4.6);
        check(v[0].state == State::Alarm, "C5c 达标未满 1s 仍告警");
        v = t.step({fire}, {B(0, 0, 10, 10), B(20, 0, 30, 10)}, 5.1);
        check(v[0].state == State::Watching, "C5d 达标满 clearSec 消警");
    }

    // C6 明火短暂丢失保留状态，超时回 IDLE
    {
        Tracker t;
        t.step({fire}, {B(0, 0, 10, 10)}, 0.0);
        auto v = t.step({}, {B(0, 0, 10, 10)}, 0.5);
        check(v.empty(), "C6a 明火丢失暂无输出");
        v = t.step({fire}, {B(0, 0, 10, 10)}, 1.0);
        check(v.size() == 1 && v[0].state == State::Watching && !v[0].enteredAlarm,
              "C6b 丢失 <lostSec 保留 WATCHING 与计时");
        v = t.step({}, {B(0, 0, 10, 10)}, 2.5);
        check(v.empty(), "C6c 丢失中无输出");
        v = t.step({}, {B(0, 0, 10, 10)}, 3.6);  // 丢失 1.1s > lostSec → 清状态
        check(v.empty(), "C6d 丢失超时后回 IDLE");
        v = t.step({fire}, {B(0, 0, 10, 10)}, 4.0);
        check(v.size() == 1 && v[0].state == State::Watching && !v[0].enteredAlarm,
              "C6e 重新出现后宽限计时从零开始");
    }

    // C7 门槛可配
    {
        Params p;
        p.minPersons = 3;
        Tracker t(p);
        t.step({fire}, {B(0, 0, 10, 10), B(20, 0, 30, 10)}, 0.0);
        const auto v = t.step({fire}, {B(0, 0, 10, 10), B(20, 0, 30, 10)}, 2.1);
        check(v[0].state == State::Alarm, "C7 门槛=3 时 2 人仍判不足");
    }

    // C8 多簇明火取最大面积
    {
        Tracker t;
        const Box big = B(300, 300, 500, 500);
        const auto v = t.step({fire, big}, {B(0, 0, 10, 10), B(20, 0, 30, 10)}, 0.0);
        check(v.size() == 1 && v[0].box.x1 == 300 && v[0].box.x2 == 500,
              "C8 代表性明火框取面积最大者");
    }

    std::printf("\n%s (failed=%d)\n", g_failed == 0 ? "ALL PASS" : "FAILED", g_failed);
    return g_failed == 0 ? 0 : 1;
}
