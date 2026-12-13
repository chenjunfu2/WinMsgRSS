#include "Scheduler.h"

#include <algorithm>
#include <climits>
#include <ctime>

namespace wmr {
namespace sched {

namespace {

u64 SplitMix64(u64& state) {
    state += 0x9E3779B97F4A7C15ull;
    u64 z = state;
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

// 每源固定种子：id 与 url 都参与，源被删后重建同名也能区分。
u64 FeedSeed(const FeedConfig& feed) {
    u64 h = Fnv1a64W(feed.url);
    h ^= Fnv1a64(reinterpret_cast<const void*>(&feed.id), sizeof(feed.id));
    return h ? h : 1;
}

// 把 epoch 秒按本地时区解释成 y/m/d，再和指定 HH:MM 组成候选时刻。
i64 LocalPointOnDay(i64 baseUnix, int dayOffset, int hour, int minute) {
    time_t t = static_cast<time_t>(baseUnix);
    struct tm tmv;
    if (::localtime_s(&tmv, &t) != 0) return -1;
    tmv.tm_mday += dayOffset;
    tmv.tm_hour = hour;
    tmv.tm_min = minute;
    tmv.tm_sec = 0;
    tmv.tm_isdst = -1;  // 让 CRT 自己判断夏令时；中国无 DST，但不要写死
    time_t cand = ::mktime(&tmv);
    if (cand == static_cast<time_t>(-1)) return -1;
    return static_cast<i64>(cand);
}

}  // namespace

u32 JitteredInterval(const FeedConfig& feed, const GlobalConf& global, u32 failCount) {
    u32 base = feed.EffectiveInterval(global);
    if (base < 30) base = 30;  // 需求 5.1：最小 30 秒

    // 失败退避：interval 连乘 2，封顶 retry_backoff_max_sec（需求 6.1）
    u64 interval = base;
    if (failCount > 0) {
        u32 shift = std::min<u32>(failCount, 20);
        interval = static_cast<u64>(base) << shift;
        u32 cap = global.retry_backoff_max_sec ? global.retry_backoff_max_sec : 3600;
        if (interval > cap) interval = cap;
        if (interval > static_cast<u64>(INT_MAX)) interval = INT_MAX;
    }

    int jitterPct = std::min<int>(global.jitter_percent, 50);
    if (jitterPct > 0) {
        // 每源固定种子 → 同一源永远落在同一个抖动偏移上（需求 6.1 的"固定随机种子"）
        u64 state = FeedSeed(feed);
        u64 r = SplitMix64(state);
        int span = jitterPct * 2 + 1;
        int delta = static_cast<int>(r % static_cast<u64>(span)) - jitterPct;
        interval = interval * static_cast<u64>(100 + delta) / 100;
    }
    if (interval < 1) interval = 1;
    return static_cast<u32>(interval);
}

i64 NextDailyAfter(const std::vector<std::wstring>& times, i64 afterUnix) {
    if (times.empty()) return -1;
    std::vector<std::pair<int, int>> points;
    for (const auto& t : times) {
        int h = 0;
        int m = 0;
        if (ParseHHMM(t, h, m)) points.emplace_back(h, m);
    }
    if (points.empty()) return -1;

    i64 best = -1;
    // 多看几天：夏令时跳过不存在的本地时刻时也能找到下一个有效点。
    for (int dayOffset = 0; dayOffset <= 8; ++dayOffset) {
        for (const auto& p : points) {
            i64 cand = LocalPointOnDay(afterUnix, dayOffset, p.first, p.second);
            if (cand < 0 || cand <= afterUnix) continue;
            if (best < 0 || cand < best) best = cand;
        }
        if (best >= 0) return best;
    }
    return best;
}

i64 NextDue(const FeedConfig& feed, const FeedStat& stat, const GlobalConf& global,
            i64 nowUnix) {
    i64 lastTrigger = FileTimeToUnix(stat.last_check_ft);
    u32 interval = JitteredInterval(feed, global, stat.fail_count);

    i64 dueByInterval;
    if (lastTrigger > 0) {
        dueByInterval = lastTrigger + interval;
    } else if (global.catchup_on_start) {
        dueByInterval = nowUnix;  // 从未抓过 → 立即抓一轮
    } else {
        dueByInterval = nowUnix + interval;
    }

    auto daily = feed.EffectiveDaily(global);
    i64 dueByDaily = NextDailyAfter(daily, lastTrigger > 0 ? lastTrigger : nowUnix - 1);

    if (dueByDaily < 0) return dueByInterval;
    return std::min(dueByInterval, dueByDaily);
}

bool IsDue(const FeedConfig& feed, const FeedStat& stat, const GlobalConf& global,
           i64 nowUnix) {
    return NextDue(feed, stat, global, nowUnix) <= nowUnix;
}

i64 NextWake(const ConfigStore& cfg, i64 nowUnix) {
    i64 best = -1;
    for (const auto& feed : cfg.feeds) {
        if (!feed.enabled) continue;
        const FeedStat* stat = cfg.FindStat(feed.id);
        FeedStat empty;
        i64 due = NextDue(feed, stat ? *stat : empty, cfg.global, nowUnix);
        if (best < 0 || due < best) best = due;
    }
    return best;
}

}  // namespace sched
}  // namespace wmr
