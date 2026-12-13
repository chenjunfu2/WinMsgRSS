#include "Commands.h"

#include <algorithm>

#include "Console.h"
#include "Fetch.h"
#include "Log.h"
#include "Parse.h"
#include "Paths.h"
#include "Scheduler.h"

namespace wmr {

namespace {

constexpr int kExitGeneric = 1;
constexpr int kExitUsage = 2;
constexpr wchar_t kVersion[] = L"1.0";

ExecResult Ok(std::wstring text) {
    ExecResult r;
    r.code = 0;
    r.out = std::move(text);
    return r;
}

ExecResult Fail(int code, std::wstring text) {
    ExecResult r;
    r.code = code;
    r.out = std::move(text);
    return r;
}

std::wstring YesNo(bool b) { return b ? L"是" : L"否"; }

std::wstring OrDash(std::wstring_view s) {
    return s.empty() ? std::wstring(L"—") : std::wstring(s);
}

bool ParseBool(std::wstring_view s, bool& out) {
    std::wstring t = ToLower(Trim(s));
    if (t == L"1" || t == L"true" || t == L"yes" || t == L"on") {
        out = true;
        return true;
    }
    if (t == L"0" || t == L"false" || t == L"no" || t == L"off") {
        out = false;
        return true;
    }
    return false;
}

bool IsHttpUrl(std::wstring_view url) {
    std::wstring lower = ToLower(url);
    return StartsWith(lower, L"http://") || StartsWith(lower, L"https://");
}

// 从 URL 取 host 作为缺省名（需求 10.3：cubk.cn 这类）
std::wstring HostOf(std::wstring_view url) {
    const size_t npos = std::wstring_view::npos;
    size_t scheme = url.find(L"://");
    size_t start = scheme == npos ? 0 : scheme + 3;
    size_t end = url.find_first_of(L"/?#", start);
    if (end == npos) end = url.size();
    std::wstring host(url.substr(start, end - start));
    size_t at = host.rfind(L'@');
    if (at != std::wstring::npos) host = host.substr(at + 1);
    size_t colon = host.rfind(L':');
    if (colon != std::wstring::npos && host.find(L']') == std::wstring::npos)
        host = host.substr(0, colon);
    if (StartsWith(ToLower(host), L"www.")) host = host.substr(4);
    return host;
}

bool ParseDailyList(std::wstring_view s, std::vector<std::wstring>& out,
                    std::wstring& err) {
    out.clear();
    std::wstring t = Trim(s);
    if (t.empty() || t == L"-" || IEquals(t, L"none")) return true;
    for (const auto& part : SplitAny(t, L",")) {
        int h = 0;
        int m = 0;
        if (!ParseHHMM(part, h, m)) {
            err = Format(L"定点格式错误：%ls（应为 HH:MM，多个用逗号分隔）", part.c_str());
            return false;
        }
        out.push_back(MakeHHMM(h, m));
    }
    return true;
}

bool SetU32Field(std::wstring_view value, u32 minV, u32 maxV, u32& out,
                 const wchar_t* name, std::wstring& err) {
    u32 v = 0;
    if (!ToU32(value, v)) {
        err = Format(L"%ls 需要是非负整数", name);
        return false;
    }
    if (v < minV || v > maxV) {
        err = Format(L"%ls 超出范围（%u..%u）", name, minV, maxV);
        return false;
    }
    out = v;
    return true;
}

bool SetBoolField(std::wstring_view value, u8& out, const wchar_t* name,
                  std::wstring& err) {
    bool b = false;
    if (!ParseBool(value, b)) {
        err = Format(L"%ls 只接受 1/0/true/false/yes/no/on/off", name);
        return false;
    }
    out = b ? 1 : 0;
    return true;
}

bool ApplyGlobalKey(CommandEnv& env, const std::wstring& key, const std::wstring& value,
                    std::wstring& err) {
    GlobalConf& g = env.cfg->global;
    std::wstring k = ToLower(key);
    if (k == L"global_interval_sec" || k == L"interval")
        return SetU32Field(value, 30, 604800, g.global_interval_sec,
                           L"global_interval_sec", err);
    if (k == L"jitter_percent" || k == L"jitter") {
        u32 v = g.jitter_percent;
        if (!SetU32Field(value, 0, 50, v, L"jitter_percent", err)) return false;
        g.jitter_percent = static_cast<u8>(v);
        return true;
    }
    if (k == L"retry_backoff_max_sec" || k == L"retry_backoff_max")
        return SetU32Field(value, 60, 86400, g.retry_backoff_max_sec,
                           L"retry_backoff_max_sec", err);
    if (k == L"max_response_bytes")
        return SetU32Field(value, 1024, 64u * 1024 * 1024, g.max_response_bytes,
                           L"max_response_bytes", err);
    if (k == L"max_items_scan" || k == L"max_items")
        return SetU32Field(value, 1, 1000, g.max_items_scan, L"max_items_scan", err);
    if (k == L"max_new_per_poll" || k == L"max_new")
        return SetU32Field(value, 1, 100, g.max_new_per_poll, L"max_new_per_poll", err);
    if (k == L"merge_per_feed_max")
        return SetU32Field(value, 1, 100, g.merge_per_feed_max, L"merge_per_feed_max", err);
    if (k == L"merge_global_max")
        return SetU32Field(value, 1, 100, g.merge_global_max, L"merge_global_max", err);
    if (k == L"slow_timeout_ms")
        return SetU32Field(value, 1000, 600000, g.slow_timeout_ms, L"slow_timeout_ms", err);
    if (k == L"serial_max_sources")
        return SetU32Field(value, 1, 10000, g.serial_max_sources, L"serial_max_sources",
                           err);
    if (k == L"parallel_workers" || k == L"workers")
        return SetU32Field(value, 1, 16, g.parallel_workers, L"parallel_workers", err);
    if (k == L"proxy_mode") {
        ProxyMode m;
        if (!ParseProxyMode(value, m)) {
            err = L"proxy_mode 只能是 auto/manual/direct";
            return false;
        }
        g.proxy_mode = static_cast<u8>(m);
        return true;
    }
    if (k == L"proxy_url") {
        g.proxy_url = Trim(value);
        return true;
    }
    if (k == L"proxy_bypass") {
        g.proxy_bypass = Trim(value);
        return true;
    }
    if (k == L"user_agent") {
        g.user_agent = Trim(value);
        if (g.user_agent.empty()) g.user_agent = L"WinMsgRSS/1.0";
        return true;
    }
    if (k == L"quiet_policy") {
        QuietPolicy p;
        if (!ParseQuietPolicy(value, p)) {
            err = L"quiet_policy 只能是 suppress/drop/always";
            return false;
        }
        g.quiet_policy = static_cast<u8>(p);
        return true;
    }
    if (k == L"first_run_seed") return SetBoolField(value, g.first_run_seed, L"first_run_seed", err);
    if (k == L"catchup_on_start") return SetBoolField(value, g.catchup_on_start, L"catchup_on_start", err);
    if (k == L"show_summary") return SetBoolField(value, g.show_summary, L"show_summary", err);
    if (k == L"log_max_bytes") {
        if (!SetU32Field(value, 16384, 256u * 1024 * 1024, g.log_max_bytes,
                         L"log_max_bytes", err))
            return false;
        if (env.isRunner) Logger::Get().Configure(g.log_max_bytes, g.log_max_files);
        return true;
    }
    if (k == L"log_max_files" || k == L"log_files") {
        u32 v = g.log_max_files;
        if (!SetU32Field(value, 0, 20, v, L"log_max_files", err)) return false;
        g.log_max_files = static_cast<u8>(v);
        if (env.isRunner) Logger::Get().Configure(g.log_max_bytes, g.log_max_files);
        return true;
    }
    if (k == L"log_level") {
        LogLevel lvl;
        if (!ParseLogLevel(value, lvl)) {
            err = L"log_level 只能是 err|warn|info|debug|all";
            return false;
        }
        g.log_level = static_cast<u8>(lvl);
        // 需求 11.1：运行中 set @global log_level 立即生效并持久化
        if (env.isRunner) Logger::Get().SetLevel(lvl);
        return true;
    }
    if (k == L"daily_times" || k == L"daily") {
        std::vector<std::wstring> times;
        if (!ParseDailyList(value, times, err)) return false;
        g.daily_times = std::move(times);
        return true;
    }
    if (k == L"notify_expire_sec" || k == L"expire")
        return SetU32Field(value, 60, 7 * 86400, g.notify_expire_sec, L"notify_expire_sec",
                           err);
    if (k == L"seen_limit")
        return SetU32Field(value, 1, 5000, g.seen_limit, L"seen_limit", err);
    if (k == L"fail_warn_threshold")
        return SetU32Field(value, 1, 1000, g.fail_warn_threshold, L"fail_warn_threshold",
                           err);
    err = Format(L"未知全局配置项：%ls（用 help 查看可用项）", key.c_str());
    return false;
}

bool ApplyFeedKey(CommandEnv& env, FeedConfig& f, const std::wstring& key,
                  const std::wstring& value, std::wstring& err) {
    std::wstring k = ToLower(key);
    if (k == L"name") {
        std::wstring v = Trim(value);
        if (v.empty()) {
            err = L"名称不能为空";
            return false;
        }
        if (env.cfg->FeedNameExists(v, f.id)) {
            err = Format(L"名称已被占用：%ls", v.c_str());
            return false;
        }
        f.name = v;
        return true;
    }
    if (k == L"url") {
        std::wstring v = Trim(value);
        if (!IsHttpUrl(v)) {
            err = L"URL 必须以 http:// 或 https:// 开头";
            return false;
        }
        f.url = v;
        return true;
    }
    if (k == L"enabled")
        return SetBoolField(value, f.enabled, L"enabled", err);
    if (k == L"follow_global") {
        if (!SetBoolField(value, f.follow_global, L"follow_global", err)) return false;
        // 关闭跟随但没有任何自身值 → 用当前全局值固化下来，避免行为突然变成 0
        if (f.follow_global == 0 && f.interval_sec == 0)
            f.interval_sec = env.cfg->global.global_interval_sec;
        return true;
    }
    if (k == L"interval" || k == L"interval_sec") {
        u32 v = 0;
        if (!ToU32(value, v)) {
            err = L"interval 需要是非负整数（0 = 跟随全局）";
            return false;
        }
        if (v != 0 && v < 30) {
            err = L"interval 最小 30 秒（0 = 跟随全局）";
            return false;
        }
        f.interval_sec = v;
        f.follow_global = v == 0 ? 1 : 0;
        return true;
    }
    if (k == L"daily" || k == L"daily_times") {
        std::vector<std::wstring> times;
        if (!ParseDailyList(value, times, err)) return false;
        f.daily_times = std::move(times);
        if (!f.daily_times.empty()) f.follow_global = 0;
        return true;
    }
    if (k == L"timeout" || k == L"timeout_ms") {
        u32 v = 0;
        if (!ToU32(value, v)) {
            err = L"timeout 需要是非负整数（毫秒，0 = 默认 15000）";
            return false;
        }
        if (v != 0 && (v < 1000 || v > 600000)) {
            err = L"timeout 范围 1000..600000 毫秒（0 = 默认 15000）";
            return false;
        }
        f.timeout_ms = v;
        return true;
    }
    if (k == L"max_items" || k == L"max_items_scan")
        return SetU32Field(value, 0, 1000, f.max_items_scan, L"max_items", err);
    if (k == L"max_new" || k == L"max_new_per_poll")
        return SetU32Field(value, 0, 100, f.max_new_per_poll, L"max_new", err);
    if (k == L"max_age" || k == L"max_age_days")
        return SetU32Field(value, 0, 36500, f.max_age_days, L"max_age", err);
    if (k == L"prefix" || k == L"title_prefix") {
        f.title_prefix = Trim(value);
        return true;
    }
    if (k == L"silent") return SetBoolField(value, f.silent, L"silent", err);
    if (k == L"quiet_policy") {
        std::wstring v = ToLower(Trim(value));
        if (v == L"inherit" || v == L"default" || v == L"255") {
            f.quiet_policy = 255;
            return true;
        }
        QuietPolicy p;
        if (!ParseQuietPolicy(v, p)) {
            err = L"quiet_policy 只能是 suppress/drop/always/inherit";
            return false;
        }
        f.quiet_policy = static_cast<u8>(p);
        return true;
    }
    if (k == L"include" || k == L"keyword_include") {
        f.keyword_include = Trim(value);
        return true;
    }
    if (k == L"exclude" || k == L"keyword_exclude") {
        f.keyword_exclude = Trim(value);
        return true;
    }
    if (k == L"auth") {
        std::wstring v = Trim(value);
        if (v.empty() || IEquals(v, L"none")) {
            f.auth_type = 0;
            f.auth_user.clear();
            f.auth_pass.clear();
            return true;
        }
        size_t colon = v.find(L':');
        if (colon == std::wstring::npos) {
            err = L"auth 格式为 user:pass";
            return false;
        }
        f.auth_type = 1;
        f.auth_user = v.substr(0, colon);
        f.auth_pass = v.substr(colon + 1);
        return true;
    }
    if (k == L"user" || k == L"auth_user") {
        f.auth_user = Trim(value);
        if (!f.auth_user.empty()) f.auth_type = 1;
        return true;
    }
    if (k == L"pass" || k == L"auth_pass") {
        f.auth_pass = value;
        if (!f.auth_pass.empty()) f.auth_type = 1;
        return true;
    }
    if (k == L"header") {
        std::wstring v = Trim(value);
        size_t colon = v.find(L':');
        if (colon == std::wstring::npos || colon == 0) {
            err = L"header 格式为 \"名称: 值\"";
            return false;
        }
        std::wstring name = Trim(v.substr(0, colon));
        std::wstring val = Trim(v.substr(colon + 1));
        bool replaced = false;
        for (auto& h : f.headers) {
            if (IEquals(h.first, name)) {
                h.second = val;
                replaced = true;
                break;
            }
        }
        if (!replaced) f.headers.emplace_back(name, val);
        return true;
    }
    if (k == L"del_header" || k == L"remove_header") {
        std::wstring name = Trim(value);
        for (auto it = f.headers.begin(); it != f.headers.end(); ++it) {
            if (IEquals(it->first, name)) {
                f.headers.erase(it);
                return true;
            }
        }
        err = Format(L"没有这个请求头：%ls", name.c_str());
        return false;
    }
    err = Format(L"未知源配置项：%ls（用 help 查看可用项）", key.c_str());
    return false;
}

FeedConfig* ResolveFeed(CommandEnv& env, std::wstring_view key, std::wstring& err) {
    FeedConfig* f = env.cfg->FindFeed(key);
    if (!f) err = Format(L"找不到源：%ls（用 list 查看）", std::wstring(key).c_str());
    return f;
}

bool SaveConfigOr(CommandEnv& env, ExecResult& fail, std::wstring_view action) {
    std::wstring err;
    if (!env.cfg->Save(err)) {
        fail = Fail(kExitGeneric, Format(L"%ls失败：%ls", std::wstring(action).c_str(),
                                         err.c_str()));
        return false;
    }
    if (env.requestWake) env.requestWake();
    return true;
}

const HistoryBatch* LastBatchForFeed(const HistoryStore& hist, u32 feedId) {
    for (auto it = hist.batches.rbegin(); it != hist.batches.rend(); ++it) {
        for (const auto& item : it->items)
            if (item.feed_id == feedId) return &*it;
    }
    return nullptr;
}

// ---------------------------------------------------------------- 各命令

ExecResult CmdList(CommandEnv& env) {
    if (env.cfg->feeds.empty())
        return Ok(L"（还没有订阅源，用 add <url> 添加）");
    i64 now = NowUnix();
    std::vector<std::vector<std::wstring>> rows;
    for (const auto& f : env.cfg->feeds) {
        const FeedStat* stat = env.cfg->FindStat(f.id);
        FeedStat empty;
        const FeedStat& st = stat ? *stat : empty;
        std::wstring due = L"—";
        if (f.enabled) due = FormatLocal(sched::NextDue(f, st, env.cfg->global, now));
        else due = L"已停用";
        std::wstring last;
        if (st.last_check_ft == 0) {
            last = L"从未抓取";
        } else if (st.fail_count > 0) {
            last = Format(L"失败（连续 %u 次）", st.fail_count);
        } else {
            last = L"成功";
        }
        rows.push_back({ToDecimal(f.id), f.name, YesNo(f.enabled == 1),
                        Format(L"%u 秒", f.EffectiveInterval(env.cfg->global)), due, last});
    }
    return Ok(RenderTable({L"ID", L"名称", L"启用", L"间隔", L"下次到期", L"上次结果"}, rows,
                          {0, 24, 0, 0, 19, 0}));
}

ExecResult CmdShow(CommandEnv& env, const std::wstring& key) {
    std::wstring err;
    FeedConfig* f = ResolveFeed(env, key, err);
    if (!f) return Fail(kExitGeneric, err);
    const FeedStat* stat = env.cfg->FindStat(f->id);
    FeedStat empty;
    const FeedStat& st = stat ? *stat : empty;
    const GlobalConf& g = env.cfg->global;
    i64 now = NowUnix();

    std::vector<std::vector<std::wstring>> rows;
    auto row = [&](const wchar_t* name, std::wstring value) {
        rows.push_back({name, std::move(value)});
    };
    row(L"ID", ToDecimal(f->id));
    row(L"名称", f->name);
    row(L"URL", f->url);
    row(L"启用", YesNo(f->enabled == 1));
    row(L"跟随全局", YesNo(f->follow_global == 1));
    row(L"间隔",
        f->follow_global || f->interval_sec == 0
            ? Format(L"%u 秒（跟随全局）", g.global_interval_sec)
            : Format(L"%u 秒（自身）", f->interval_sec));
    auto daily = f->EffectiveDaily(g);
    row(L"定点", daily.empty() ? std::wstring(L"—") : Join(daily, L","));
    row(L"超时", f->timeout_ms ? Format(L"%u ms", f->timeout_ms)
                              : std::wstring(L"15000 ms（默认）"));
    row(L"扫描条数", f->max_items_scan ? Format(L"%u", f->max_items_scan)
                                      : Format(L"%u（全局）", g.max_items_scan));
    row(L"单轮上限", f->max_new_per_poll ? Format(L"%u", f->max_new_per_poll)
                                        : Format(L"%u（全局）", g.max_new_per_poll));
    row(L"最大年龄", f->max_age_days ? Format(L"%u 天", f->max_age_days)
                                    : std::wstring(L"不限"));
    row(L"标题前缀", OrDash(f->title_prefix));
    row(L"静默", YesNo(f->silent == 1));
    row(L"静默策略", Format(L"%ls", QuietPolicyName(f->EffectiveQuiet(g))));
    row(L"关键字包含", OrDash(f->keyword_include));
    row(L"关键字排除", OrDash(f->keyword_exclude));
    row(L"认证", f->auth_type == 1 ? Format(L"basic（%ls）", f->auth_user.c_str())
                                   : std::wstring(L"none"));
    if (!f->headers.empty()) {
        std::wstring hs;
        for (const auto& h : f->headers) {
            if (!hs.empty()) hs.append(L"；");
            hs.append(h.first).append(L": ").append(h.second);
        }
        row(L"请求头", hs);
    }
    row(L"下次到期", f->enabled ? FormatLocal(sched::NextDue(*f, st, g, now))
                                : std::wstring(L"已停用"));
    row(L"上次检查", FormatLocalFileTime(st.last_check_ft));
    row(L"上次成功", FormatLocalFileTime(st.last_success_ft));
    row(L"连续失败", ToDecimal(st.fail_count));
    row(L"ETag", OrDash(st.etag));
    row(L"Last-Modified", OrDash(st.last_modified));
    row(L"已见条目", ToDecimal(st.seen.size()));
    if (env.hist) {
        const HistoryBatch* b = LastBatchForFeed(*env.hist, f->id);
        row(L"最近批次", b ? Format(L"#%llu（%ls，%zu 条）",
                                    static_cast<unsigned long long>(b->batch_id),
                                    FormatLocalFileTime(b->time_ft).c_str(), b->items.size())
                           : std::wstring(L"—"));
    }
    return Ok(RenderTable({L"项", L"值"}, rows, {0, 100}));
}

ExecResult CmdAdd(CommandEnv& env, const std::vector<std::wstring>& args) {
    if (args.size() < 2) return Fail(kExitUsage, CommandUsage(L"add"));
    FeedConfig f;
    f.url = args[1];
    if (!IsHttpUrl(f.url)) {
        return Fail(kExitUsage, L"URL 必须以 http:// 或 https:// 开头\n" +
                                    CommandUsage(L"add"));
    }
    const GlobalConf& g = env.cfg->global;
    for (size_t i = 2; i < args.size(); ++i) {
        std::wstring opt = ToLower(args[i]);
        auto value = [&](std::wstring& out) {
            if (i + 1 >= args.size()) return false;
            out = args[++i];
            return true;
        };
        std::wstring v;
        std::wstring err;
        if (opt == L"--name") {
            if (!value(f.name)) return Fail(kExitUsage, L"--name 缺少值");
        } else if (opt == L"--interval") {
            if (!value(v)) return Fail(kExitUsage, L"--interval 缺少值");
            u32 n = 0;
            if (!ToU32(v, n)) return Fail(kExitUsage, L"--interval 需要是非负整数");
            if (n != 0 && n < 30) return Fail(kExitUsage, L"--interval 最小 30 秒（0 = 跟随全局）");
            f.interval_sec = n;
            f.follow_global = n == 0 ? 1 : 0;
        } else if (opt == L"--daily") {
            if (!value(v)) return Fail(kExitUsage, L"--daily 缺少值");
            if (!ParseDailyList(v, f.daily_times, err)) return Fail(kExitUsage, err);
            if (!f.daily_times.empty()) f.follow_global = 0;
        } else if (opt == L"--timeout") {
            if (!value(v)) return Fail(kExitUsage, L"--timeout 缺少值");
            u32 n = 0;
            if (!ToU32(v, n)) return Fail(kExitUsage, L"--timeout 需要是非负整数（毫秒）");
            if (n != 0 && (n < 1000 || n > 600000))
                return Fail(kExitUsage, L"--timeout 范围 1000..600000 毫秒（0 = 默认）");
            f.timeout_ms = n;
        } else if (opt == L"--prefix") {
            if (!value(v)) return Fail(kExitUsage, L"--prefix 缺少值");
            f.title_prefix = v;
        } else if (opt == L"--silent") {
            f.silent = 1;
        } else if (opt == L"--max-items") {
            if (!value(v)) return Fail(kExitUsage, L"--max-items 缺少值");
            u32 n = 0;
            if (!ToU32(v, n) || n > 1000) return Fail(kExitUsage, L"--max-items 范围 0..1000");
            f.max_items_scan = n;
        } else if (opt == L"--max-new") {
            if (!value(v)) return Fail(kExitUsage, L"--max-new 缺少值");
            u32 n = 0;
            if (!ToU32(v, n) || n > 100) return Fail(kExitUsage, L"--max-new 范围 0..100");
            f.max_new_per_poll = n;
        } else if (opt == L"--max-age") {
            if (!value(v)) return Fail(kExitUsage, L"--max-age 缺少值");
            u32 n = 0;
            if (!ToU32(v, n)) return Fail(kExitUsage, L"--max-age 需要是非负整数");
            f.max_age_days = n;
        } else if (opt == L"--include") {
            if (!value(v)) return Fail(kExitUsage, L"--include 缺少值");
            f.keyword_include = v;
        } else if (opt == L"--exclude") {
            if (!value(v)) return Fail(kExitUsage, L"--exclude 缺少值");
            f.keyword_exclude = v;
        } else if (opt == L"--auth") {
            if (!value(v)) return Fail(kExitUsage, L"--auth 缺少值");
            size_t colon = v.find(L':');
            if (colon == std::wstring::npos)
                return Fail(kExitUsage, L"--auth 格式为 user:pass");
            f.auth_type = 1;
            f.auth_user = v.substr(0, colon);
            f.auth_pass = v.substr(colon + 1);
        } else if (opt == L"--header") {
            if (!value(v)) return Fail(kExitUsage, L"--header 缺少值");
            size_t colon = v.find(L':');
            if (colon == std::wstring::npos || colon == 0)
                return Fail(kExitUsage, L"--header 格式为 \"名称: 值\"");
            f.headers.emplace_back(Trim(v.substr(0, colon)), Trim(v.substr(colon + 1)));
        } else if (opt == L"--disabled") {
            f.enabled = 0;
        } else {
            return Fail(kExitUsage, Format(L"未知选项：%ls\n%ls", args[i].c_str(),
                                           CommandUsage(L"add").c_str()));
        }
    }

    for (const auto& e : env.cfg->feeds) {
        if (IEquals(e.url, f.url))
            return Fail(kExitGeneric, Format(L"该 URL 已存在：源 #%u %ls", e.id,
                                             e.name.c_str()));
    }
    if (f.name.empty()) {
        f.name = HostOf(f.url);
        if (f.name.empty()) f.name = L"feed";
    }
    if (env.cfg->FeedNameExists(f.name)) {
        std::wstring unique = env.cfg->MakeUniqueName(f.name);
        f.name = unique;
    }

    f.id = env.cfg->next_feed_id++;
    env.cfg->feeds.push_back(f);
    FeedStat& stat = env.cfg->EnsureStat(f.id);
    (void)stat;

    ExecResult fail;
    if (!SaveConfigOr(env, fail, L"保存配置")) return fail;
    LogF(LogLevel::Info, L"config", L"新增源 #%u %ls %ls", f.id, f.name.c_str(),
         f.url.c_str());

    std::wstring added = Format(L"已添加源 #%u %ls（%ls）", f.id, f.name.c_str(),
                                f.url.c_str());
    if (!env.isRunner) {
        // 冷添加：只写文件，不假装抓过（需求 10.3）
        return Ok(added +
                  L"\n配置已保存，暂未获取历史（运行者启动后首次抓取会记录基线）");
    }
    if (!env.cfg->global.first_run_seed) {
        return Ok(added +
                  L"\nfirst_run_seed=0：下一轮抓取会按普通新条目处理（会通知全部条目）");
    }

    // 运行者在跑：立即首抓记基线（需求 10.3）
    FeedConfig& created = env.cfg->feeds.back();
    HttpSession session;
    std::wstring herr;
    if (!session.Open(env.cfg->global, herr))
        return Ok(added + L"\n首次抓取未执行：" + herr);
    FetchRequest req = MakeFetchRequest(created, env.cfg->FindStat(created.id),
                                        env.cfg->global);
    FetchResult fr = session.Fetch(req);
    FeedStat& st = env.cfg->EnsureStat(created.id);
    st.last_check_ft = NowFileTime();
    if (!fr.ok) {
        SaveConfigOr(env, fail, L"保存配置");
        return Ok(added + Format(L"\n首次抓取失败：%ls（将在下一轮重试）", fr.error.c_str()));
    }
    if (fr.notModified) {
        SaveConfigOr(env, fail, L"保存配置");
        return Ok(added + L"\n首次抓取返回 304（未记录新基线）");
    }
    ParsedFeed parsed = ParseFeed(fr.body, created.EffectiveMaxScan(env.cfg->global));
    if (!parsed.ok) {
        SaveConfigOr(env, fail, L"保存配置");
        return Ok(added + Format(L"\n首次抓取解析失败：%ls", parsed.error.c_str()));
    }
    st.last_success_ft = st.last_check_ft;
    st.fail_count = 0;
    st.etag = fr.etag;
    st.last_modified = fr.lastModified;
    u32 limit = env.cfg->global.seen_limit ? env.cfg->global.seen_limit : 500;
    for (const auto& item : parsed.items) st.AddSeen(ItemGuidHash(item.guid), limit);
    SaveConfigOr(env, fail, L"保存配置");
    return Ok(added + Format(L"\n%zu 条历史已记录（首抓只记 ID，不通知）",
                             parsed.items.size()));
}

ExecResult CmdSet(CommandEnv& env, const std::vector<std::wstring>& args) {
    if (args.size() < 3) return Fail(kExitUsage, CommandUsage(L"set"));
    std::wstring target = args[1];
    std::wstring key = args[2];
    std::vector<std::wstring> rest(args.begin() + 3, args.end());
    std::wstring value = Join(rest, L" ");
    std::wstring err;
    std::wstring lowerKey = ToLower(key);
    // 允许清空的键：值可以省略（例如 `set @global proxy_url`）
    bool clearable = lowerKey == L"prefix" || lowerKey == L"title_prefix" ||
                     lowerKey == L"include" || lowerKey == L"keyword_include" ||
                     lowerKey == L"exclude" || lowerKey == L"keyword_exclude" ||
                     lowerKey == L"pass" || lowerKey == L"auth_pass" ||
                     lowerKey == L"proxy_url" || lowerKey == L"proxy_bypass" ||
                     lowerKey == L"daily" || lowerKey == L"daily_times" ||
                     lowerKey == L"user_agent";
    if (target == L"@global" || IEquals(target, L"global")) {
        if (args.size() < 4 && !clearable)
            return Fail(kExitUsage, L"缺少值\n" + CommandUsage(L"set"));
        if (!ApplyGlobalKey(env, key, value, err)) return Fail(kExitUsage, err);
        ExecResult fail;
        if (!SaveConfigOr(env, fail, L"保存配置")) return fail;
        LogF(LogLevel::Info, L"config", L"全局 %ls = %ls", key.c_str(), value.c_str());
        return Ok(Format(L"已设置全局 %ls = %ls", key.c_str(), value.c_str()));
    }
    FeedConfig* f = ResolveFeed(env, target, err);
    if (!f) return Fail(kExitGeneric, err);
    if (args.size() < 4 && !clearable)
        return Fail(kExitUsage, L"缺少值\n" + CommandUsage(L"set"));
    if (value.empty() && !clearable)
        return Fail(kExitUsage, L"缺少值\n" + CommandUsage(L"set"));
    if (!ApplyFeedKey(env, *f, key, value, err)) return Fail(kExitUsage, err);
    ExecResult fail;
    if (!SaveConfigOr(env, fail, L"保存配置")) return fail;
    LogF(LogLevel::Info, L"config", L"源 #%u 的 %ls = %ls", f->id, key.c_str(),
         value.c_str());
    return Ok(Format(L"已设置源 #%u（%ls）的 %ls = %ls", f->id, f->name.c_str(), key.c_str(),
                     value.c_str()));
}

ExecResult CmdRemove(CommandEnv& env, const std::wstring& key) {
    std::wstring err;
    FeedConfig* f = ResolveFeed(env, key, err);
    if (!f) return Fail(kExitGeneric, err);
    u32 id = f->id;
    std::wstring name = f->name;
    env.cfg->feeds.erase(env.cfg->feeds.begin() + (f - env.cfg->feeds.data()));
    env.cfg->RemoveStat(id);
    ExecResult fail;
    if (!SaveConfigOr(env, fail, L"保存配置")) return fail;
    LogF(LogLevel::Info, L"config", L"删除源 #%u %ls", id, name.c_str());
    return Ok(Format(L"已删除源 #%u %ls（历史记录保留）", id, name.c_str()));
}

ExecResult CmdToggle(CommandEnv& env, const std::wstring& key, bool enable) {
    std::wstring err;
    FeedConfig* f = ResolveFeed(env, key, err);
    if (!f) return Fail(kExitGeneric, err);
    f->enabled = enable ? 1 : 0;
    ExecResult fail;
    if (!SaveConfigOr(env, fail, L"保存配置")) return fail;
    LogF(LogLevel::Info, L"config", L"%ls 源 #%u %ls", enable ? L"启用" : L"停用", f->id,
         f->name.c_str());
    return Ok(Format(L"已%ls源 #%u %ls", enable ? L"启用" : L"停用", f->id,
                     f->name.c_str()));
}

ExecResult CmdTest(CommandEnv& env, const std::wstring& url) {
    if (!IsHttpUrl(url)) return Fail(kExitUsage, L"URL 必须以 http:// 或 https:// 开头");
    HttpSession session;
    std::wstring err;
    if (!session.Open(env.cfg->global, err)) return Fail(kExitGeneric, err);
    FetchRequest req;
    req.url = url;
    req.timeoutMs = 15000;
    req.maxBytes = env.cfg->global.max_response_bytes ? env.cfg->global.max_response_bytes
                                                     : 2097152;
    FetchResult fr = session.Fetch(req);
    std::vector<std::vector<std::wstring>> rows;
    rows.push_back({L"URL", url});
    rows.push_back({L"HTTP", fr.httpStatus ? ToDecimal(fr.httpStatus) : std::wstring(L"—")});
    rows.push_back({L"耗时", Format(L"%llu ms", static_cast<unsigned long long>(fr.elapsedMs))});
    if (!fr.ok) {
        rows.push_back({L"结果", L"失败"});
        rows.push_back({L"原因", fr.error});
        return Fail(kExitGeneric, RenderTable({L"项", L"值"}, rows, {0, 100}));
    }
    if (fr.notModified) {
        rows.push_back({L"结果", L"304 未修改"});
        return Ok(RenderTable({L"项", L"值"}, rows, {0, 100}));
    }
    ParsedFeed parsed = ParseFeed(fr.body, env.cfg->global.max_items_scan);
    rows.push_back({L"字节", Format(L"%zu", fr.body.size())});
    rows.push_back({L"内容类型", OrDash(fr.contentType)});
    rows.push_back({L"ETag", OrDash(fr.etag)});
    rows.push_back({L"Last-Modified", OrDash(fr.lastModified)});
    if (!parsed.ok) {
        rows.push_back({L"结果", L"解析失败"});
        rows.push_back({L"原因", parsed.error});
        return Fail(kExitGeneric, RenderTable({L"项", L"值"}, rows, {0, 100}));
    }
    rows.push_back({L"源标题", OrDash(parsed.feedTitle)});
    rows.push_back({L"条目", ToDecimal(parsed.items.size())});
    rows.push_back({L"首条", parsed.items.empty() ? std::wstring(L"—")
                                                  : parsed.items.front().title});
    return Ok(RenderTable({L"项", L"值"}, rows, {0, 120}));
}

ExecResult CmdStatus(CommandEnv& env) {
    const Paths& paths = Paths::Get();
    const GlobalConf& g = env.cfg->global;
    u32 enabled = 0;
    for (const auto& f : env.cfg->feeds)
        if (f.enabled) ++enabled;

    std::vector<std::vector<std::wstring>> rows;
    if (!env.runner.running) {
        rows.push_back({L"运行者", L"未运行（本地文件模式）"});
        rows.push_back({L"配置文件", paths.config});
        rows.push_back({L"历史文件", paths.history});
        rows.push_back({L"日志文件", paths.logFile});
        rows.push_back({L"源数", Format(L"%zu（启用 %u）", env.cfg->feeds.size(), enabled)});
        rows.push_back({L"全局间隔",
                        Format(L"%u 秒（抖动 %u%%）", g.global_interval_sec,
                               static_cast<unsigned>(g.jitter_percent))});
        rows.push_back({L"代理模式", ProxyModeName(g.Proxy())});
        rows.push_back({L"系统代理", DescribeSystemProxy()});
        rows.push_back({L"日志级别",
                        Format(L"%ls", LogLevelName(static_cast<LogLevel>(g.log_level)))});
        rows.push_back({L"提示", L"本地模式以独占方式直接读写 config.dat；"
                                  L"运行者启动时请先退出其它客户端。"});
    } else {
        i64 now = NowUnix();
        i64 up = env.runner.startUnix > 0 ? now - env.runner.startUnix : 0;
        rows.push_back({L"运行者", Format(L"运行中（PID %u）", env.runner.pid)});
        rows.push_back({L"启动时间", FormatLocal(env.runner.startUnix)});
        rows.push_back({L"已运行", FormatElapsed(up)});
        rows.push_back({L"配置文件", paths.config});
        rows.push_back({L"日志文件", paths.logFile});
        rows.push_back({L"源数", Format(L"%zu（启用 %u）", env.cfg->feeds.size(), enabled)});
        rows.push_back({L"全局间隔",
                        Format(L"%u 秒（抖动 %u%%）", g.global_interval_sec,
                               static_cast<unsigned>(g.jitter_percent))});
        if (env.runner.nextWakeUnix > 0) {
            i64 delta = env.runner.nextWakeUnix - now;
            rows.push_back({L"下次唤醒", Format(L"%ls（%ls后）",
                                               FormatLocal(env.runner.nextWakeUnix).c_str(),
                                               delta > 0 ? FormatElapsed(delta).c_str()
                                                         : L"立即")});
        } else {
            rows.push_back({L"下次唤醒", L"无启用源"});
        }
        rows.push_back({L"代理模式", ProxyModeName(g.Proxy())});
        rows.push_back({L"系统代理", DescribeSystemProxy()});
        rows.push_back({L"日志级别",
                        Format(L"%ls", LogLevelName(static_cast<LogLevel>(g.log_level)))});
    }

    std::wstring text = RenderTable({L"项", L"值"}, rows, {0, 100});
    if (!env.cfg->feeds.empty()) {
        text.append(L"\r\n\r\n");
        std::vector<std::vector<std::wstring>> feedRows;
        for (const auto& f : env.cfg->feeds) {
            const FeedStat* stat = env.cfg->FindStat(f.id);
            FeedStat empty;
            const FeedStat& st = stat ? *stat : empty;
            std::wstring last;
            if (st.last_check_ft == 0) last = L"从未抓取";
            else if (st.fail_count > 0) last = Format(L"失败（连续 %u 次）", st.fail_count);
            else last = L"成功";
            feedRows.push_back({ToDecimal(f.id), f.name,
                                FormatLocalFileTime(st.last_success_ft),
                                FormatLocalFileTime(st.last_check_ft), ToDecimal(st.fail_count),
                                last});
        }
        text.append(RenderTable({L"ID", L"名称", L"上次成功", L"上次检查", L"连续失败",
                                 L"上次结果"},
                                feedRows, {0, 20, 0, 0, 0, 0}));
    }
    return Ok(text);
}

ExecResult CmdHistory(CommandEnv& env, const std::vector<std::wstring>& args) {
    u32 limit = 20;
    std::wstring feedKey;
    bool lastOnly = false;
    bool showItems = false;
    bool unreadOnly = false;
    bool peek = false;
    for (size_t i = 1; i < args.size(); ++i) {
        std::wstring opt = ToLower(args[i]);
        if (opt == L"--limit") {
            if (i + 1 >= args.size()) return Fail(kExitUsage, L"--limit 缺少值");
            if (!ToU32(args[++i], limit) || limit == 0)
                return Fail(kExitUsage, L"--limit 需要是正整数");
        } else if (opt == L"--feed") {
            if (i + 1 >= args.size()) return Fail(kExitUsage, L"--feed 缺少值");
            feedKey = args[++i];
        } else if (opt == L"--last") {
            lastOnly = true;
        } else if (opt == L"--items") {
            showItems = true;
        } else if (opt == L"--unread") {
            unreadOnly = true;
        } else if (opt == L"--peek") {
            peek = true;
        } else {
            return Fail(kExitUsage, Format(L"未知选项：%ls\n%ls", args[i].c_str(),
                                           CommandUsage(L"history").c_str()));
        }
    }
    if (peek && !unreadOnly)
        return Fail(kExitUsage, L"--peek 只能与 --unread 一起使用\n" + CommandUsage(L"history"));
    if (!env.hist) return Fail(kExitGeneric, L"无法打开 history.dat");

    u32 feedId = 0;
    std::wstring feedName;
    if (!feedKey.empty()) {
        FeedConfig* f = env.cfg->FindFeed(feedKey);
        if (f) {
            feedId = f->id;
            feedName = f->name;
        } else {
            // 源可能已被删除：历史里冗余存了名字
            u64 numeric = 0;
            if (ToU64(feedKey, numeric)) feedId = static_cast<u32>(numeric);
            feedName = feedKey;
        }
    }

    std::vector<const HistoryBatch*> picked;
    for (const auto& b : env.hist->batches) {
        if (unreadOnly && b.batch_id < env.hist->unread_batch_id) continue;
        bool match = true;
        if (feedId || !feedName.empty()) {
            match = false;
            for (const auto& item : b.items) {
                if (feedId && item.feed_id == feedId) {
                    match = true;
                    break;
                }
                if (!feedName.empty() && !feedId && IEquals(item.feed_name, feedName)) {
                    match = true;
                    break;
                }
            }
        }
        if (match) picked.push_back(&b);
    }
    if (lastOnly && !picked.empty()) picked = {picked.back()};
    else if (!lastOnly && limit > 0 && picked.size() > limit)
        picked.erase(picked.begin(), picked.begin() + (picked.size() - limit));

    if (picked.empty()) {
        if (unreadOnly) return Ok(L"（没有未读批次）");
        return Ok(L"（没有历史记录）");
    }

    std::vector<std::vector<std::wstring>> rows;
    size_t totalItems = 0;
    for (const HistoryBatch* b : picked) {
        std::vector<const HistoryItem*> items;
        for (const auto& item : b->items) {
            if (feedId && item.feed_id != feedId) continue;
            if (!feedName.empty() && !feedId && !IEquals(item.feed_name, feedName)) continue;
            items.push_back(&item);
        }
        if (items.empty()) continue;
        totalItems += items.size();

        std::wstring source;
        if (!feedName.empty()) {
            source = items.front()->feed_name;
        } else {
            std::vector<std::wstring> names;
            for (const auto* item : items) {
                bool seen = false;
                for (const auto& n : names)
                    if (IEquals(n, item->feed_name)) seen = true;
                if (!seen) names.push_back(item->feed_name);
            }
            source = names.size() == 1 ? names.front()
                                       : Format(L"%zu 个源", names.size());
        }
        bool merged = b->toast_count < items.size();
        rows.push_back({FormatLocalFileTime(b->time_ft), source, ToDecimal(items.size()),
                        Format(L"（批次 #%llu，共 %zu 条%ls）",
                               static_cast<unsigned long long>(b->batch_id), items.size(),
                               merged ? L"，已合并" : L"")});
        if (showItems) {
            for (const auto* item : items) {
                rows.push_back({L"", L"", L"",
                                Format(L"└ %ls  %ls", item->title.c_str(),
                                       item->link.c_str())});
            }
        }
    }

    std::wstring text =
        RenderTable({L"时间", L"源", L"条数", L"标题"}, rows, {0, 16, 0, 0});
    text.append(Format(L"\r\n\r\n共 %zu 个批次、%zu 条记录", picked.size(), totalItems));

    if (unreadOnly) {
        if (peek) {
            text.append(L"\r\n（--peek：未推进未读指针）");
        } else if (!env.historyWritable) {
            text.append(L"\r\n（本地文件模式：未推进未读指针）");
        } else {
            env.hist->MarkAllRead();
            std::wstring err;
            if (!env.hist->Save(err)) {
                text.append(L"\r\n（推进未读指针失败：").append(err).append(L"）");
            } else {
                text.append(L"\r\n（已推进未读指针）");
            }
        }
    }
    return Ok(text);
}

ExecResult CmdStop(CommandEnv& env) {
    if (!env.isRunner) return Ok(L"当前无运行实例");
    if (env.requestStop) env.requestStop();
    return Ok(L"已请求运行者落盘并退出");
}

}  // namespace

std::wstring VersionString() {
    return Format(L"WinMsgRSS %ls（C++20 / MSVC，单文件、零第三方依赖）", kVersion);
}

std::wstring GeneralHelp() {
    return std::wstring(
               L"WinMsgRSS —— 无界面 RSS/Atom 后台通知器\n"
               L"用法：WinMsgRSS [--run] [--loglevel <级别>] [--dump] [命令]\n"
               L"\n"
               L"命令（本地文件模式与运行者管道模式共用）：\n"
               L"  help [命令]             显示帮助\n"
               L"  status                  运行者状态、代理、各源最近结果\n"
               L"  list                    源列表（ID/名称/启用/间隔/下次到期/上次结果）\n"
               L"  show <id|名称>          源详情（含 ETag、已见数、最近批次）\n"
               L"  add <url> [选项]        新增源，add 可看完整选项\n"
               L"  set <id|名称> <键> <值> 修改源配置项\n"
               L"  set @global <键> <值>   修改全局配置项\n"
               L"  remove <id|名称>        删除源（历史保留，STAT 删除）\n"
               L"  enable <id|名称>        启用源\n"
               L"  disable <id|名称>       停用源\n"
               L"  test <url>              试抓一次：不写任何文件\n"
               L"  history [选项]          通知历史（--unread/--peek/--items 等）\n"
               L"  stop                    请求运行者落盘并优雅退出\n"
               L"  exit / quit             退出 REPL\n"
               L"\n"
               L"全局选项：\n"
               L"  --run                   以常驻运行者身份启动（与子命令互斥）\n"
               L"  --loglevel <err|warn|info|debug|all>  仅覆盖本次启动的日志阈值\n"
               L"  --dump                  崩溃时生成 minidump（默认不生成）\n"
               L"  --version               显示版本\n"
               L"  --uninstall             清理 AUMID 注册表项与开始菜单快捷方式\n"
               L"\n"
               L"提示：config.dat 中的密码为明文存储，该文件等同凭据，请勿随意外发。");
}

std::wstring CommandUsage(std::wstring_view cmd) {
    std::wstring c = ToLower(cmd);
    if (c == L"add") {
        return std::wstring(
            L"用法：add <url> [选项]\n"
            L"  --name <名称>          源名称（缺省从 host 生成，重名自动加 -2）\n"
            L"  --interval <秒>        抓取间隔，0 或省略 = 跟随全局（最小 30）\n"
            L"  --daily HH:MM,HH:MM    自身定点（本地时间）\n"
            L"  --timeout <毫秒>       每源超时，0 或省略 = 15000\n"
            L"  --prefix <前缀>        通知标题前缀\n"
            L"  --silent               只入库不通知\n"
            L"  --max-items <N>        只解析前 N 条（0 = 继承全局）\n"
            L"  --max-new <N>          单轮最多通知 N 条（0 = 继承全局）\n"
            L"  --max-age <天数>       只通知 N 天内发布的条目（0 = 不限）\n"
            L"  --include <关键词>     标题/摘要必须包含（子串）\n"
            L"  --exclude <关键词>     命中则丢弃（子串）\n"
            L"  --auth <user:pass>     HTTP Basic 认证\n"
            L"  --header \"K: V\"       自定义请求头（可重复）\n"
            L"  --disabled             添加后先停用");
    }
    if (c == L"set") {
        return std::wstring(
            L"用法：set <id|名称> <键> <值>\n"
            L"      set @global <键> <值>\n"
            L"源键：name url enabled follow_global interval daily timeout max_items max_new\n"
            L"      max_age prefix silent quiet_policy include exclude auth user pass\n"
            L"      header del_header\n"
            L"全局键：global_interval_sec jitter_percent retry_backoff_max_sec\n"
            L"      max_response_bytes max_items_scan max_new_per_poll merge_per_feed_max\n"
            L"      merge_global_max slow_timeout_ms serial_max_sources parallel_workers\n"
            L"      proxy_mode proxy_url proxy_bypass user_agent quiet_policy\n"
            L"      first_run_seed catchup_on_start log_max_bytes log_max_files log_level\n"
            L"      daily_times notify_expire_sec seen_limit fail_warn_threshold show_summary");
    }
    if (c == L"history") {
        return std::wstring(
            L"用法：history [选项]\n"
            L"  --limit <N>      批次数，默认 20\n"
            L"  --feed <id|名称> 只看某源\n"
            L"  --last           只看最近一批\n"
            L"  --items          展开条目明细（标题 + 链接）\n"
            L"  --unread         只看未读批次，并推进未读指针\n"
            L"  --peek           配合 --unread：只看不推进");
    }
    if (c == L"show") return L"用法：show <id|名称>";
    if (c == L"remove") return L"用法：remove <id|名称>";
    if (c == L"enable") return L"用法：enable <id|名称>";
    if (c == L"disable") return L"用法：disable <id|名称>";
    if (c == L"test") return L"用法：test <url>";
    if (c == L"stop") return L"用法：stop（请求运行者落盘并退出）";
    if (c == L"list") return L"用法：list";
    if (c == L"status") return L"用法：status";
    if (c == L"help") return L"用法：help [命令]";
    return L"用法：" + c + L"（用 help 查看命令列表）";
}

ExecResult ExecuteCommand(std::wstring_view line, CommandEnv& env) {
    auto args = SplitCommandLine(line);
    if (args.empty()) return Ok(L"");
    std::wstring cmd = ToLower(args[0]);

    if (cmd == L"help" || cmd == L"?") {
        if (args.size() >= 2) return Ok(CommandUsage(args[1]));
        return Ok(GeneralHelp());
    }
    if (cmd == L"--help" || cmd == L"-h") return Ok(GeneralHelp());
    if (cmd == L"--version" || cmd == L"version") return Ok(VersionString());
    if (cmd == L"status") return CmdStatus(env);
    if (cmd == L"list") return CmdList(env);
    if (cmd == L"show") {
        if (args.size() < 2) return Fail(kExitUsage, CommandUsage(L"show"));
        return CmdShow(env, args[1]);
    }
    if (cmd == L"add") return CmdAdd(env, args);
    if (cmd == L"set") return CmdSet(env, args);
    if (cmd == L"remove" || cmd == L"rm") {
        if (args.size() < 2) return Fail(kExitUsage, CommandUsage(L"remove"));
        return CmdRemove(env, args[1]);
    }
    if (cmd == L"enable") {
        if (args.size() < 2) return Fail(kExitUsage, CommandUsage(L"enable"));
        return CmdToggle(env, args[1], true);
    }
    if (cmd == L"disable") {
        if (args.size() < 2) return Fail(kExitUsage, CommandUsage(L"disable"));
        return CmdToggle(env, args[1], false);
    }
    if (cmd == L"test") {
        if (args.size() != 2) return Fail(kExitUsage, CommandUsage(L"test"));
        return CmdTest(env, args[1]);
    }
    if (cmd == L"history") return CmdHistory(env, args);
    if (cmd == L"stop") return CmdStop(env);

    return Fail(kExitUsage,
                Format(L"未知命令：%ls\n\n%ls", args[0].c_str(), GeneralHelp().c_str()));
}

}  // namespace wmr
