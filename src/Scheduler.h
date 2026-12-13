// Scheduler.h —— next_due 计算（需求 6.1）。
//
// 纯函数，不持有状态、不发请求：给定配置与 STAT 就能算出"下次该什么时候抓"，
// 让运行者的 list 输出和主循环用同一份逻辑，不会出现两套解释。
#pragma once

#include <vector>

#include "Config.h"
#include "Util.h"

namespace wmr {
namespace sched {

// 抖动后的间隔（秒）：间隔 * (1 ± jitter_percent%)，再叠加失败退避。
// 每源固定随机种子，避免每轮抖动变化导致同域名请求挤在一起（需求 6.1）。
u32 JitteredInterval(const FeedConfig& feed, const GlobalConf& global, u32 failCount);

// 下一个严格大于 afterUnix 的定点时刻（本地时间解释 HH:MM）；无定点返回 -1。
i64 NextDailyAfter(const std::vector<std::wstring>& times, i64 afterUnix);

// next_due = min(last_trigger + jitter(interval), 下一个 daily 点)。
// 从未抓过的源：catchup_on_start=1 → 立即到期；否则等一个间隔。
i64 NextDue(const FeedConfig& feed, const FeedStat& stat, const GlobalConf& global,
            i64 nowUnix);

bool IsDue(const FeedConfig& feed, const FeedStat& stat, const GlobalConf& global,
           i64 nowUnix);

// 所有启用源里最早的到期时刻；没有启用源时返回 -1。
i64 NextWake(const ConfigStore& cfg, i64 nowUnix);

}  // namespace sched
}  // namespace wmr
