// Config.h —— config.dat 的读写与内存模型（需求 4.2 / 5）。
//
// 设计：一个文件、一把锁、一次写。CONF（配置）+ STAT（每源抓取状态）都在同一份
// 文件里，配置与状态不会分裂；写之前把旧内容整份复制成 .bak（需求 4.4）。
#pragma once

#include <windows.h>

#include <string>
#include <vector>

#include "Paths.h"
#include "Util.h"

namespace wmr {

// ---------------------------------------------------------------- 枚举

enum class ProxyMode : u8 { Auto = 0, Manual = 1, Direct = 2 };
enum class QuietPolicy : u8 { Suppress = 0, Drop = 1, Always = 2 };

const wchar_t* ProxyModeName(ProxyMode m);
const wchar_t* QuietPolicyName(QuietPolicy p);
bool ParseProxyMode(std::wstring_view s, ProxyMode& out);
bool ParseQuietPolicy(std::wstring_view s, QuietPolicy& out);

// ---------------------------------------------------------------- 结构

struct GlobalConf {
    u32 global_interval_sec = 600;
    u8 jitter_percent = 15;
    u32 retry_backoff_max_sec = 3600;
    u32 max_response_bytes = 2097152;
    u32 max_items_scan = 50;
    u32 max_new_per_poll = 5;
    u32 merge_per_feed_max = 3;
    u32 merge_global_max = 6;
    u32 slow_timeout_ms = 5000;
    u32 serial_max_sources = 30;
    u32 parallel_workers = 4;
    u8 proxy_mode = static_cast<u8>(ProxyMode::Auto);
    std::wstring proxy_url;
    std::wstring proxy_bypass;
    std::wstring user_agent = L"WinMsgRSS/1.0";
    u8 quiet_policy = static_cast<u8>(QuietPolicy::Suppress);
    u8 first_run_seed = 1;
    u8 catchup_on_start = 1;
    u32 log_max_bytes = 1048576;
    u8 log_max_files = 4;
    std::vector<std::wstring> daily_times;  // "HH:MM"

    // —— 以下为 v1 段尾追加字段（需求 4.5 兼容策略），旧版本忽略 ——
    u8 log_level = 2;            // 0=err 1=warn 2=info 3=debug（需求 11.1）
    u8 show_summary = 0;         // 通知正文追加摘要 60 字（需求 9.2，默认关）
    u32 notify_expire_sec = 43200;  // 通知过期时间，默认 12 小时
    u32 seen_limit = 500;        // 每源保留的已见哈希数（需求 8.3）
    u32 fail_warn_threshold = 10;   // 连续失败到多少条记 warn（需求 13.1）

    ProxyMode Proxy() const { return static_cast<ProxyMode>(proxy_mode); }
};

struct FeedConfig {
    u32 id = 0;
    std::wstring name;
    std::wstring url;
    u8 enabled = 1;
    u8 follow_global = 1;
    u32 interval_sec = 0;                 // 0=跟随全局
    std::vector<std::wstring> daily_times;  // 空=跟随全局
    u32 timeout_ms = 0;                   // 0=内置默认 15000
    u32 max_items_scan = 0;               // 0=继承全局
    u32 max_new_per_poll = 0;             // 0=继承全局
    u32 max_age_days = 0;                 // 0=不限
    std::wstring title_prefix;
    u8 silent = 0;
    u8 quiet_policy = 255;                // 255=继承全局
    std::wstring keyword_include;
    std::wstring keyword_exclude;
    u8 auth_type = 0;                     // 0=none 1=basic
    std::wstring auth_user;
    std::wstring auth_pass;
    std::vector<std::pair<std::wstring, std::wstring>> headers;

    // 派生规则（需求 5.3）
    u32 EffectiveInterval(const GlobalConf& g) const {
        return (follow_global || interval_sec == 0) ? g.global_interval_sec
                                                    : interval_sec;
    }
    std::vector<std::wstring> EffectiveDaily(const GlobalConf& g) const {
        return (follow_global || daily_times.empty()) ? g.daily_times : daily_times;
    }
    u32 EffectiveTimeoutMs() const { return timeout_ms ? timeout_ms : 15000; }
    u32 EffectiveMaxScan(const GlobalConf& g) const {
        return max_items_scan ? max_items_scan : g.max_items_scan;
    }
    u32 EffectiveMaxNew(const GlobalConf& g) const {
        return max_new_per_poll ? max_new_per_poll : g.max_new_per_poll;
    }
    QuietPolicy EffectiveQuiet(const GlobalConf& g) const {
        return quiet_policy == 255 ? static_cast<QuietPolicy>(g.quiet_policy)
                                   : static_cast<QuietPolicy>(quiet_policy);
    }
};

struct FeedStat {
    u32 feed_id = 0;
    u64 last_check_ft = 0;
    u64 last_success_ft = 0;
    u32 fail_count = 0;
    std::wstring etag;
    std::wstring last_modified;
    std::vector<u64> seen;  // 最近 N 个已见条目的 FNV-1a 64

    bool SeenContains(u64 h) const;
    void AddSeen(u64 h, u32 limit);  // 追加并裁剪到 limit
};

// ---------------------------------------------------------------- 存储

enum class OpenStatus {
    Ok,                  // 已打开并加载（可能是刚重建的默认配置）
    SharingViolation,    // 被占用 → 退出码 3
    VersionTooNew,       // 由更新版本创建 → 拒绝启动
    CorruptUnrecoverable,// 配置损坏且 .bak 也救不回来 → 退出码 4
    IoError,
};

const wchar_t* OpenStatusText(OpenStatus s);

class ConfigStore {
public:
    ConfigStore() = default;
    ~ConfigStore();
    ConfigStore(const ConfigStore&) = delete;
    ConfigStore& operator=(const ConfigStore&) = delete;

    // 独占打开（FILE_SHARE_NONE，需求 3.4），加载并做 CRC/版本校验；
    // 文件不存在或为空则生成默认配置并落盘。
    OpenStatus Open(std::wstring& err);
    void Close();
    // 管道线程仍可能在使用数据时调用：放弃句柄但不关闭（进程退出由系统回收）
    void Abandon() {
        h_ = INVALID_HANDLE_VALUE;
        fileSize_ = 0;
    }
    bool IsOpen() const { return h_ != INVALID_HANDLE_VALUE; }

    // 整份写：先把当前文件内容复制到 .bak，再覆盖写。调用方自行决定调用频率
    // （批次结束后一次，需求 4.4）。
    bool Save(std::wstring& err);

    // 仅刷到 .bak / 主文件（内部用），公共接口只暴露 Save。
    std::vector<u8> Serialize() const;
    bool Parse(const std::vector<u8>& data, std::wstring& err, bool& versionTooNew);

    // —— 数据 ——
    GlobalConf global;
    std::vector<FeedConfig> feeds;
    std::vector<FeedStat> stats;
    u32 next_feed_id = 1;

    // —— 辅助 ——
    FeedConfig* FindFeed(std::wstring_view idOrName);
    const FeedConfig* FindFeed(std::wstring_view idOrName) const;
    FeedStat* FindStat(u32 feedId);
    const FeedStat* FindStat(u32 feedId) const;
    FeedStat& EnsureStat(u32 feedId);
    void RemoveStat(u32 feedId);
    bool FeedNameExists(std::wstring_view name, u32 exceptId = 0) const;
    std::wstring MakeUniqueName(std::wstring_view base) const;

    // 把看过的哈希裁到 seen_limit（写盘前调用，避免无限增长）
    void TrimSeen();

private:
    bool WriteBytes(const std::vector<u8>& data, std::wstring& err);
    bool CopyCurrentToBak();
    bool ReadAll(std::vector<u8>& out) const;

    HANDLE h_ = INVALID_HANDLE_VALUE;
    u32 fileSize_ = 0;
};

}  // namespace wmr
