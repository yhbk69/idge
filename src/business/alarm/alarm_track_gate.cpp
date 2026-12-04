// ============================================================================
// alarm_track_gate.cpp - 见头文件契约与 tests/test_alarm_track.cpp 断言清单
// ============================================================================
#include "alarm_track_gate.h"

#include <algorithm>

namespace alarmtrack {

namespace {

// 已 recorded 轨迹的"随动门槛"：与新框 IoU ≥ 此值才认为同一目标小幅移动，
// 锚点跟着走；介于 iouThr 与此值之间的"重叠但不同位"（交接班、并前后到）
// 只保命不挪锚，锚点迟早跌出匹配阈值，后来者走新候选路径出报警（审计 P2-2）。
constexpr float kRecordedKeepIou = 0.6f;

float iouOf(const Box &a, const Box &b)
{
    const float ix1 = std::max(a.x, b.x);
    const float iy1 = std::max(a.y, b.y);
    const float ix2 = std::min(a.x + a.w, b.x + b.w);
    const float iy2 = std::min(a.y + a.h, b.y + b.h);
    const float inter = std::max(0.0f, ix2 - ix1) * std::max(0.0f, iy2 - iy1);
    return inter / (a.w * a.h + b.w * b.h - inter + 1e-6f);
}

} // namespace

bool Gate::observe(const TrackKey &key, const Box &box, long long nowNs,
                   const Params &params, bool allowRecord)
{
    // 闸门可脱离 ConfigManager 单测，因此在这里收口非法参数，避免 standalone
    // 调用把 iouThr/时长配成负数或 >1 后出现“全匹配/永不过期”的隐性行为。
    const float iouThr = std::clamp(params.iouThr, 0.0f, 1.0f);
    const long long minAliveNs = std::max(0LL, params.minAliveNs);
    const long long keepNs = std::max(0LL, params.keepNs);
    const int minHits = std::max(1, params.minHits);

    std::vector<Track> &tracks = tracks_[key];
    prune(tracks, nowNs, keepNs);

    // 与本批已命中的轨迹跳过（lastHitNs==nowNs 即"本批已计过"）：
    // 同批重复框（NMS 漏网的近重叠框）不该把 hits 灌成两倍，
    // hits 的口径必须是"命中的批次数"。
    int bestIdx = -1;
    float bestIou = iouThr;
    for (size_t t = 0; t < tracks.size(); ++t) {
        if (tracks[t].lastHitNs == nowNs) continue;
        const float iou = iouOf(tracks[t].box, box);
        if (iou > bestIou) { bestIou = iou; bestIdx = (int)t; }
    }

    Track *track = nullptr;
    if (bestIdx >= 0) {
        track = &tracks[(size_t)bestIdx];
        // 见 kRecordedKeepIou 注释：未报警的候选照常随动收敛；已 recorded 的
        // 只有高重叠才挪锚，防止后来者把 recorded 轨迹的框接力成自己的位置。
        if (!track->recorded || bestIou >= kRecordedKeepIou)
            track->box = box;
        track->lastHitNs = nowNs;
        track->hits++;
    } else {
        tracks.push_back(Track{box, nowNs, nowNs, 1, false});
        track = &tracks.back();
        // 脏配置 minHits<=0 时按 1 处理，但新候选仍不“首帧即报”。
        if (params.minHits < 1) return false;
    }

    if (track->recorded) return false;
    if (track->hits < minHits) return false;
    if (nowNs - track->firstHitNs < minAliveNs) return false;
    if (!allowRecord) return false;   // 兜底窗口未开：不置 recorded，下批重试

    track->recorded = true;
    return true;
}

void Gate::reset()
{
    tracks_.clear();
}

int Gate::trackCount(const TrackKey &key) const
{
    const auto it = tracks_.find(key);
    return it == tracks_.end() ? 0 : (int)it->second.size();
}

void Gate::prune(std::vector<Track> &tracks, long long nowNs, long long keepNs)
{
    tracks.erase(std::remove_if(tracks.begin(), tracks.end(),
                                [nowNs, keepNs](const Track &t) {
                                    return nowNs - t.lastHitNs > keepNs;
                                }),
                 tracks.end());
}

} // namespace alarmtrack
