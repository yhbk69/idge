// ============================================================================
// test_ladder_guard.cpp - 登高守护规则引擎离线自检（合成框，不需要权重/配置/GUI）
// ============================================================================
// 契约清单（移植自 detect_ladderguard.py / 登高守护实现方案.md §7 的合成框验证）：
//   C1  整梯框+上半段子框聚合成一个并集框，底边取真梯底（子框底边会造成假违规）
//   C2  不相交的两把梯子不被合并
//   C3  攀爬者几何：水平中心在梯框±0.2W 且脚高于梯底≥0.2H
//   C4  扶梯人几何：非攀爬者、脚贴梯底±0.15H、水平距梯框≤0.8W；路人两者都不是
//   C5  攀爬者绝不能同时算扶梯人（否则违规永远报不出来）
//   C6  退化梯框（宽/高≤1）不产出任何分类
//   C7  状态机时序：IDLE→CLIMBING→(无扶梯人2.2s)ALARM→(扶梯人连续1.1s)CLIMBING
//       →(再脱离2.5s)ALARM→(下梯)IDLE→(梯子丢失1.2s)销毁重建新身份
//   C8  ALARM 沿只报一次：持续违规帧 enteredAlarm 不再置位
//   C9  多梯独立：一把梯违规不影响另一把的 IDLE
//   C10 无梯子 → 守护不激活（空结果）
//   C11 梯框小幅抖动跨帧仍是同一身份（IoU 跟踪）
// 仓库根运行：./build/build_rk3588_linux/test_ladder_guard，rc 0=PASS 1=FAIL
// ============================================================================
#include "ladder_guard.h"

#include <cstdio>
#include <vector>

using namespace ladderguard;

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

// 梯框 (100,100)-(200,500)：W=100 H=400
static const Box kLadder = B(100, 100, 200, 500);
// 梯上的人：中心 x=150，脚 y=300（高于梯底 200 ≥ 0.2H=80）
static const Box kClimber = B(130, 150, 170, 300);
// 梯下扶梯人：中心 x=80（距梯框 20 ≤ 0.8W），脚 y=500 贴梯底
static const Box kSpotter = B(60, 400, 100, 500);
// 路人：水平距梯框 220 > 0.8W
static const Box kPasser = B(400, 400, 440, 500);

int main()
{
    // C1 / C2 梯框聚合
    {
        const auto merged = mergeLadders({kLadder, B(110, 100, 190, 300, 0.8f)});
        check(merged.size() == 1 && merged[0].y2 == 500 && merged[0].conf == 0.9f,
              "C1 整梯+子框聚合并集且底边取真梯底");
        const auto two = mergeLadders({kLadder, B(600, 100, 700, 500)});
        check(two.size() == 2, "C2 不相交梯子不合并");
    }

    // C3 / C4 / C5 / C6 几何分类
    {
        const Params p;
        std::vector<Box> climbers, spotters;
        classifyPersons(kLadder, {kClimber, kSpotter, kPasser}, p, climbers, spotters);
        check(climbers.size() == 1 && climbers[0].y2 == 300, "C3 攀爬者几何");
        check(spotters.size() == 1 && spotters[0].x1 == 60, "C4 扶梯人几何且路人排除");
        classifyPersons(kLadder, {kClimber}, p, climbers, spotters);
        check(climbers.size() == 1 && spotters.empty(), "C5 攀爬者不算扶梯人");
        classifyPersons(B(100, 100, 100.5f, 500), {kClimber, kSpotter}, p, climbers, spotters);
        check(climbers.empty() && spotters.empty(), "C6 退化梯框不分类");
    }

    // C7 / C8 / C11 状态机时序
    {
        Tracker tr;
        auto views = tr.step({kLadder}, {}, 0.0);
        check(views.size() == 1 && views[0].state == State::Idle, "C7a 仅梯子 IDLE");
        const int gid = views[0].id;

        views = tr.step({kLadder}, {kClimber}, 0.5);
        check(views[0].state == State::Climbing && !views[0].enteredAlarm, "C7b 上梯 CLIMBING");
        check(views[0].id == gid, "C11 同框跨帧同身份");

        views = tr.step({B(102, 101, 202, 501)}, {kClimber}, 2.6);
        check(views[0].state == State::Alarm && views[0].enteredAlarm, "C7c 无扶梯人超 grace 升 ALARM");
        check(views[0].id == gid, "C11 抖框跨帧同身份");

        views = tr.step({kLadder}, {kClimber}, 3.0);
        check(views[0].state == State::Alarm && !views[0].enteredAlarm, "C8 持续违规不重复置沿");

        views = tr.step({kLadder}, {kClimber, kSpotter}, 3.5);
        check(views[0].state == State::Alarm, "C7d 扶梯人刚到场尚未满 clear 仍 ALARM");
        views = tr.step({kLadder}, {kClimber, kSpotter}, 4.6);
        check(views[0].state == State::Climbing, "C7e 扶梯人连续在场满 clear 消警");

        views = tr.step({kLadder}, {kClimber}, 5.0);
        check(views[0].state == State::Climbing, "C7f 扶梯人离开重新计 grace");
        views = tr.step({kLadder}, {kClimber}, 7.5);
        check(views[0].state == State::Alarm && views[0].enteredAlarm, "C7g 再脱离超 grace 二次 ALARM");

        views = tr.step({kLadder}, {}, 8.0);
        check(views[0].state == State::Idle, "C7h 下梯回 IDLE");

        views = tr.step({}, {}, 9.0);
        check(views.empty(), "C10 无梯子守护不激活");
        // 销毁只发生在"梯子缺席的帧"上累计满 lostSec；梯子回来那帧会先匹配旧状态机
        views = tr.step({}, {}, 10.1);
        check(views.empty(), "C7i 缺席帧累计丢失计时");
        views = tr.step({kLadder}, {}, 10.2);
        check(views.size() == 1 && views[0].id != gid && views[0].state == State::Idle,
              "C7i 丢失超 lostSec 销毁并重建新身份");
    }

    // C9 多梯独立
    {
        Tracker tr;
        const Box ladder2 = B(600, 100, 700, 500);
        const Box climber2 = B(630, 150, 670, 300);
        auto views = tr.step({kLadder, ladder2}, {kClimber}, 0.0);
        check(views.size() == 2 && views[0].state == State::Climbing
                  && views[1].state == State::Idle,
              "C9a 一把梯有人另一把 IDLE");
        views = tr.step({kLadder, ladder2}, {kClimber, climber2}, 0.1);
        views = tr.step({kLadder, ladder2}, {kClimber, climber2}, 2.5);
        check(views[0].state == State::Alarm && views[1].state == State::Alarm,
              "C9b 两把梯各自独立升 ALARM");
        views = tr.step({kLadder, ladder2}, {kClimber, climber2, kSpotter}, 2.6);
        check(views[0].state == State::Alarm && views[1].state == State::Alarm,
              "C9c 只给第一把梯配扶梯人不影响第二把");
    }

    std::printf(g_failed ? "RESULT: FAIL (%d)\n" : "RESULT: PASS\n", g_failed);
    return g_failed ? 1 : 0;
}