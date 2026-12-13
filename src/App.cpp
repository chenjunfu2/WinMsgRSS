#include "App.h"

#include <algorithm>
#include <atomic>
#include <thread>
#include <vector>

#include "Console.h"
#include "Fetch.h"
#include "Notify.h"
#include "Parse.h"
#include "Paths.h"
#include "Scheduler.h"

namespace wmr {

namespace {

// 一次批次的抓取快照：抓取期间不持有锁，配置可能被管道线程改掉，
// 应用结果时按 feed_id 重新查一遍（源被删了就丢弃结果）。
struct FeedPlan {
    FeedConfig feed;
    FeedStat stat;
    u32 maxScan = 50;
    u32 maxNew = 5;
};

struct FetchOutcome {
    FetchResult fetch;
    ParsedFeed parsed;
    u64 checkFt = 0;
};

// 待通知条目：已经离开配置引用，避免通知阶段再碰 cfg_。
struct PendingItem {
    u32 feedId = 0;
    std::wstring feedName;
    std::wstring title;
    std::wstring link;
    std::wstring guid;
    std::wstring summary;
    std::wstring titlePrefix;
    bool silent = false;
    QuietPolicy quiet = QuietPolicy::Suppress;
    u32 maxNew = 5;
};

bool PassFilters(const FeedConfig& feed, const ParsedItem& item, i64 now) {
    if (feed.max_age_days > 0) {
        i64 cutoff = now - static_cast<i64>(feed.max_age_days) * 86400;
        if (item.published > 0 && item.published < cutoff) return false;
    }
    if (!feed.keyword_exclude.empty()) {
        std::wstring ex = ToLower(feed.keyword_exclude);
        if (ToLower(item.title).find(ex) != std::wstring::npos ||
            ToLower(item.summary).find(ex) != std::wstring::npos)
            return false;
    }
    if (!feed.keyword_include.empty()) {
        std::wstring inc = ToLower(feed.keyword_include);
        if (ToLower(item.title).find(inc) == std::wstring::npos &&
            ToLower(item.summary).find(inc) == std::wstring::npos)
            return false;
    }
    return true;
}

std::wstring TrimForSummary(const std::wstring& s, size_t maxChars) {
    if (s.size() <= maxChars) return s;
    std::wstring out = s.substr(0, maxChars - 1);
    out.push_back(L'…');
    return out;
}

}  // namespace

App::~App() { Shutdown(); }

int App::Run(const RunnerOptions& options) {
    opts_ = options;
    pid_ = ::GetCurrentProcessId();
    startUnix_ = NowUnix();
    const Paths& paths = Paths::Get();


    // 1) 运行者互斥：拿到即唯一实例（需求 3.2 / 3.3）
    mutex_ = ::CreateMutexW(nullptr, TRUE, paths.MutexName().c_str());
    if (!mutex_) {
        ReportFatal(L"创建运行者互斥量失败。");
        return 1;
    }
    if (::GetLastError() == ERROR_ALREADY_EXISTS) {
        ReportFatal(L"WinMsgRSS 运行者已启动，本次启动退出。");
        return 5;
    }

    // 崩溃处理器要在任何可能崩溃的代码之前装好；日志目录先建出来。
    EnsureDir(paths.logDir);
    InstallCrashHandler(paths, opts_.dumpEnabled);

    // 2) 配置（独占持有到进程结束）
    std::wstring err;
    OpenStatus cfgStatus = cfg_.Open(err);
    if (cfgStatus != OpenStatus::Ok) {
        std::wstring text = err;
        if (cfgStatus == OpenStatus::SharingViolation) {
            text.append(L"\n请退出正在使用配置的其它 WinMsgRSS 客户端后重试。");
            ReportFatal(text);
            return 3;
        }
        ReportFatal(text);
        return 4;
    }
    startupNotice_ = err;

    // 3) 历史（同规则）
    std::wstring histErr;
    OpenStatus histStatus = hist_.Open(histErr);
    if (histStatus != OpenStatus::Ok) {
        if (histStatus == OpenStatus::SharingViolation) {
            ReportFatal(histErr + L"\n请退出正在使用历史文件的其它 WinMsgRSS 客户端后重试。");
            return 3;
        }
        ReportFatal(histErr);
        return 4;
    }
    if (!histErr.empty()) {
        if (!startupNotice_.empty()) startupNotice_.append(L"\n");
        startupNotice_.append(histErr);
    }

    // 4) 日志
    LogLevel level = opts_.hasLogLevelOverride
                         ? opts_.logLevelOverride
                         : static_cast<LogLevel>(cfg_.global.log_level);
    std::wstring logErr;
    if (!Logger::Get().Open(paths, cfg_.global.log_max_bytes, cfg_.global.log_max_files,
                            level, logErr)) {
        // 日志打不开不阻断常驻：运行者宁可少日志也要能通知
        ::MessageBoxW(nullptr, logErr.c_str(), L"WinMsgRSS 日志不可用", MB_OK | MB_ICONWARNING);
    }
    LogF(LogLevel::Info, L"main", L"运行者启动：PID=%u，源 %zu 个，代理 %ls", pid_,
         cfg_.feeds.size(), ProxyModeName(cfg_.global.Proxy()));
    if (!startupNotice_.empty())
        LogF(LogLevel::Warn, L"config", L"%ls", startupNotice_.c_str());
    if (opts_.hasLogLevelOverride)
        LogF(LogLevel::Info, L"main", L"--loglevel 覆盖本次日志阈值为 %ls",
             LogLevelName(level));

    // 5) AUMID（幂等；失败只告警，不影响已有通知能力）
    std::wstring aumidErr;
    if (!RegisterAumid(paths, aumidErr))
        LogF(LogLevel::Warn, L"notify", L"AUMID 注册失败：%ls", aumidErr.c_str());

    // 6) 隐藏顶层窗口 + 定时器 + 事件 + 管道
    if (!InitWindow()) LogF(LogLevel::Err, L"main", L"创建隐藏窗口失败（错误 %lu）",
                           ::GetLastError());
    if (!InitTimerAndEvents()) {
        LogF(LogLevel::Err, L"main", L"创建定时器/事件失败（错误 %lu）", ::GetLastError());
        ReportFatal(L"创建定时器失败，无法调度抓取。");
        return 1;
    }
    if (!StartServer()) {
        // 管道不可用则客户端无法管理配置，但不值得直接退出：仍然按计划抓取并通知
        LogF(LogLevel::Err, L"main", L"命名管道不可用，客户端将无法连接");
    }

    // 7) 主循环
    MainLoop();

    // 8) 收尾：落盘、关句柄、释放互斥
    Shutdown();
    return 0;
}

bool App::InitWindow() {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &App::WndProc;
    wc.hInstance = ::GetModuleHandleW(nullptr);
    wc.lpszClassName = L"WinMsgRSS.MsgWindow";
    ::RegisterClassExW(&wc);  // 已注册（错误 1410）不影响后续 CreateWindow
    hwnd_ = ::CreateWindowExW(0, wc.lpszClassName, L"WinMsgRSS", WS_POPUP, 0, 0, 0, 0,
                              nullptr, nullptr, wc.hInstance, this);
    if (!hwnd_) return false;
    // 必须是顶层窗口：message-only 窗口收不到 WM_POWERBROADCAST（handoff §4.12）
    ::ShowWindow(hwnd_, SW_HIDE);
    return true;
}

bool App::InitTimerAndEvents() {
    stopEvent_ = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    wakeEvent_ = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    // 需求 6.3：普通 waitable timer，不用 HIGH_RESOLUTION（会阻止系统进入深度睡眠）
    timer_ = ::CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
    return stopEvent_ && wakeEvent_ && timer_;
}

bool App::StartServer() {
    auto exec = [this](const std::wstring& cmd) -> ExecResult {
        std::lock_guard<std::recursive_mutex> lock(state_);
        CommandEnv env;
        env.cfg = &cfg_;
        env.hist = &hist_;
        env.isRunner = true;
        env.runner.running = true;
        env.runner.pid = pid_;
        env.runner.startUnix = startUnix_;
        env.runner.nextWakeUnix = nextWake_.load();
        env.requestStop = [this] {
            stop_.store(true);
            if (stopEvent_) ::SetEvent(stopEvent_);
        };
        env.requestWake = [this] {
            if (wakeEvent_) ::SetEvent(wakeEvent_);
        };
        return ExecuteCommand(cmd, env);
    };
    auto onStop = [this] {
        stop_.store(true);
        if (stopEvent_) ::SetEvent(stopEvent_);
    };
    std::wstring err;
    if (!server_.Start(Paths::Get().PipeName(), exec, onStop, err)) {
        LogF(LogLevel::Err, L"ipc", L"%ls", err.c_str());
        return false;
    }
    LogF(LogLevel::Info, L"ipc", L"管道已就绪：%ls", Paths::Get().PipeName().c_str());
    return true;
}

LRESULT CALLBACK App::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    App* self = reinterpret_cast<App*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<App*>(cs->lpCreateParams);
        ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    }
    if (self) return self->HandleMessage(hwnd, msg, wParam, lParam);
    return ::DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT App::HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_POWERBROADCAST:
            if (wParam == PBT_APMRESUMEAUTOMATIC || wParam == PBT_APMRESUMESUSPEND) {
                // 需求 6.2：唤醒后立即补抓一轮，并重算全部 next_due
                LogF(LogLevel::Info, L"main", L"系统从休眠中恢复，触发补抓");
                catchup_.store(true);
                if (wakeEvent_) ::SetEvent(wakeEvent_);
            }
            return TRUE;
        case WM_TIMECHANGE:
            // 定点依赖墙钟：时间被改了就重算
            LogF(LogLevel::Info, L"main", L"系统时间被修改，重算调度");
            if (wakeEvent_) ::SetEvent(wakeEvent_);
            return 0;
        case WM_QUERYENDSESSION:
            SaveAll();
            LogF(LogLevel::Info, L"main", L"系统会话结束，已落盘");
            return TRUE;
        case WM_ENDSESSION:
            if (wParam) {
                stop_.store(true);
                if (stopEvent_) ::SetEvent(stopEvent_);
            }
            return 0;
        default:
            break;
    }
    return ::DefWindowProcW(hwnd, msg, wParam, lParam);
}

void App::MainLoop() {
    for (;;) {
        if (stop_.load()) break;
        if (catchup_.exchange(false)) {
            RunBatch(true);
            continue;
        }
        i64 now = NowUnix();
        i64 next = 0;
        {
            std::lock_guard<std::recursive_mutex> lock(state_);
            next = sched::NextWake(cfg_, now);
        }
        nextWake_.store(next);
        if (next >= 0 && next <= now) {
            RunBatch(false);
            continue;
        }
        i64 delayMs = next < 0 ? 3600000 : (next - now) * 1000;
        if (delayMs < 0) delayMs = 0;
        LARGE_INTEGER due{};
        due.QuadPart = -delayMs * 10000;  // 负数 = 相对时间（100ns 单位）
        ::SetWaitableTimer(timer_, &due, 0, nullptr, nullptr, FALSE);

        HANDLE handles[3] = {timer_, stopEvent_, wakeEvent_};
        DWORD r = ::MsgWaitForMultipleObjectsEx(3, handles, INFINITE, QS_ALLINPUT,
                                                MWMO_INPUTAVAILABLE);
        if (r == WAIT_OBJECT_0) {
            RunBatch(false);
        } else if (r == WAIT_OBJECT_0 + 1) {
            stop_.store(true);
        } else if (r == WAIT_OBJECT_0 + 2) {
            ::ResetEvent(wakeEvent_);
        } else if (r == WAIT_OBJECT_0 + 3) {
            MSG msg;
            while (::PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                ::TranslateMessage(&msg);
                ::DispatchMessageW(&msg);
            }
        }
    }
}

void App::RunBatch(bool catchupAll) {
    GlobalConf global;
    std::vector<FeedPlan> plans;
    {
        std::lock_guard<std::recursive_mutex> lock(state_);
        global = cfg_.global;
        i64 now = NowUnix();
        for (const auto& f : cfg_.feeds) {
            if (!f.enabled) continue;
            const FeedStat* stat = cfg_.FindStat(f.id);
            FeedStat empty;
            const FeedStat& st = stat ? *stat : empty;
            if (!catchupAll && !sched::IsDue(f, st, global, now)) continue;
            FeedPlan p;
            p.feed = f;
            p.stat = st;
            p.maxScan = f.EffectiveMaxScan(global);
            p.maxNew = f.EffectiveMaxNew(global);
            plans.push_back(std::move(p));
        }
    }
    if (plans.empty()) return;

    const u64 batchStart = ::GetTickCount64();
    LogF(LogLevel::Debug, L"batch", L"开始抓取：%zu 个源%s", plans.size(),
         catchupAll ? L"（补抓）" : L"");

    std::vector<FetchOutcome> outcomes(plans.size());
    std::wstring sessionErr;
    HttpSession session;
    if (!session.Open(global, sessionErr)) {
        LogF(LogLevel::Err, L"batch", L"创建 HTTP 会话失败：%ls", sessionErr.c_str());
        return;
    }

    auto runOne = [&](size_t idx) {
        const FeedPlan& plan = plans[idx];
        FetchOutcome& out = outcomes[idx];
        FetchRequest req = MakeFetchRequest(plan.feed, &plan.stat, global);
        out.fetch = session.Fetch(req);
        out.checkFt = NowFileTime();
        if (out.fetch.ok && !out.fetch.notModified)
            out.parsed = ParseFeed(out.fetch.body, plan.maxScan);
        if (!out.fetch.ok) {
            std::wstring tag = L"feed:" + plan.feed.name;
            LogF(LogLevel::Warn, tag, L"%ls", out.fetch.error.c_str());
        } else if (!out.fetch.notModified && !out.parsed.ok) {
            std::wstring tag = L"feed:" + plan.feed.name;
            LogF(LogLevel::Warn, tag, L"%ls", out.parsed.error.c_str());
        }
    };

    // 需求 7.6：源数少→串行；慢源（timeout > slow_timeout_ms）直接进线程池
    std::vector<size_t> serialIdx;
    std::vector<size_t> poolIdx;
    for (size_t i = 0; i < plans.size(); ++i) {
        if (plans[i].feed.EffectiveTimeoutMs() > global.slow_timeout_ms)
            poolIdx.push_back(i);
        else
            serialIdx.push_back(i);
    }
    bool usePool = plans.size() > global.serial_max_sources || !poolIdx.empty();

    if (!usePool) {
        for (size_t i = 0; i < plans.size(); ++i) runOne(i);
    } else if (poolIdx.empty()) {
        for (size_t i : serialIdx) runOne(i);
    } else {
        // 线程数上限 = parallel_workers，串行队列占 1 个名额（需求 7.6）
        size_t workers = std::max<u32>(1, global.parallel_workers);
        if (!serialIdx.empty()) workers = workers > 1 ? workers - 1 : 1;
        workers = std::min(workers, poolIdx.size());
        std::atomic<size_t> nextPool{0};
        std::vector<std::thread> threads;
        threads.reserve(workers);
        for (size_t w = 0; w < workers; ++w) {
            threads.emplace_back([&] {
                EnsureWinrtApartment();
                for (;;) {
                    size_t k = nextPool.fetch_add(1);
                    if (k >= poolIdx.size()) break;
                    runOne(poolIdx[k]);
                }
            });
        }
        for (size_t i : serialIdx) runOne(i);
        for (auto& t : threads) t.join();
    }

    // —— 应用阶段（持锁）：更新 STAT、写历史、发通知、落盘 ——
    std::lock_guard<std::recursive_mutex> lock(state_);
    const i64 now = NowUnix();
    std::vector<PendingItem> pending;
    u32 okCount = 0;
    u32 notModifiedCount = 0;
    u32 failCount = 0;

    for (size_t i = 0; i < plans.size(); ++i) {
        const FeedPlan& plan = plans[i];
        FetchOutcome& out = outcomes[i];
        FeedConfig* feed = cfg_.FindFeed(ToDecimal(plan.feed.id));
        if (!feed) continue;  // 抓取期间被删了
        FeedStat& st = cfg_.EnsureStat(plan.feed.id);
        st.last_check_ft = out.checkFt;

        std::wstring tag = L"feed:" + feed->name;
        if (!out.fetch.ok) {
            ++st.fail_count;
            ++failCount;
            LogF(LogLevel::Warn, tag, L"抓取失败（连续 %u 次）：%ls", st.fail_count,
                 out.fetch.error.c_str());
            if (st.fail_count == global.fail_warn_threshold) {
                LogF(LogLevel::Warn, tag,
                     L"已连续失败 %u 次；不自动停用，请检查 URL/网络（需求 13.1）",
                     st.fail_count);
            }
            continue;
        }
        if (out.fetch.notModified) {
            // 需求 7.2：304 只更新 last_check_ft，不解析、不通知
            st.fail_count = 0;
            ++notModifiedCount;
            LogF(LogLevel::Debug, tag, L"304 未修改（%llu ms）",
                 static_cast<unsigned long long>(out.fetch.elapsedMs));
            continue;
        }
        if (!out.parsed.ok) {
            ++st.fail_count;
            ++failCount;
            LogF(LogLevel::Warn, tag, L"解析失败：%ls", out.parsed.error.c_str());
            continue;
        }

        ++okCount;
        st.fail_count = 0;
        st.last_success_ft = out.checkFt;
        st.etag = out.fetch.etag;
        st.last_modified = out.fetch.lastModified;
        u32 seenLimit = global.seen_limit ? global.seen_limit : 500;
        bool seedOnly = global.first_run_seed != 0 && st.seen.empty();
        size_t added = 0;
        for (const auto& item : out.parsed.items) {
            u64 hash = ItemGuidHash(item.guid);
            if (seedOnly) {
                // 需求 8.3：首次订阅只记 ID 不通知
                st.AddSeen(hash, seenLimit);
                continue;
            }
            if (st.SeenContains(hash)) continue;
            st.AddSeen(hash, seenLimit);
            if (!PassFilters(*feed, item, now)) continue;
            PendingItem pi;
            pi.feedId = feed->id;
            pi.feedName = feed->name;
            pi.title = item.title;
            pi.link = item.link;
            pi.guid = item.guid;
            pi.summary = item.summary;
            pi.titlePrefix = feed->title_prefix;
            pi.silent = feed->silent != 0;
            pi.quiet = feed->EffectiveQuiet(global);
            pi.maxNew = plan.maxNew;
            pending.push_back(std::move(pi));
            ++added;
        }
        if (seedOnly) {
            LogF(LogLevel::Info, tag, L"首轮基线：%zu 条（只记 ID，不通知）",
                 out.parsed.items.size());
        } else if (added > 0) {
            LogF(LogLevel::Info, tag, L"新条目 %zu 条（HTTP %u，%llu ms）", added,
                 out.fetch.httpStatus,
                 static_cast<unsigned long long>(out.fetch.elapsedMs));
        } else {
            LogF(LogLevel::Debug, tag, L"无新条目（解析 %zu 条，%llu ms）",
                 out.parsed.items.size(),
                 static_cast<unsigned long long>(out.fetch.elapsedMs));
        }
    }

    size_t feedWithNews = 0;
    u32 toastCount = 0;
    if (!pending.empty()) {
        std::vector<NotifyMessage> messages;
        std::vector<std::wstring> globalParts;
        std::vector<u32> groupOrder;
        std::vector<std::vector<size_t>> groups;
        for (size_t i = 0; i < pending.size(); ++i) {
            size_t gi = groupOrder.size();
            for (size_t k = 0; k < groupOrder.size(); ++k) {
                if (groupOrder[k] == pending[i].feedId) {
                    gi = k;
                    break;
                }
            }
            if (gi == groupOrder.size()) {
                groupOrder.push_back(pending[i].feedId);
                groups.emplace_back();
            }
            groups[gi].push_back(i);
        }

        // 两级合并（需求 9.3）：先站点内，再全局
        for (const auto& idxs : groups) {
            const PendingItem& first = pending[idxs.front()];
            if (first.silent || first.quiet == QuietPolicy::Drop) continue;  // 只入库不通知
            ++feedWithNews;
            globalParts.push_back(Format(L"%ls %zu 条", first.feedName.c_str(), idxs.size()));
            bool suppress = first.quiet == QuietPolicy::Suppress;
            if (idxs.size() > global.merge_per_feed_max) {
                NotifyMessage m;
                m.title = Format(L"%ls：%zu 条更新", first.feedName.c_str(), idxs.size());
                std::vector<std::wstring> sample;
                for (size_t k = 0; k < idxs.size() && k < 5; ++k)
                    sample.push_back(pending[idxs[k]].title);
                std::wstring body = Join(sample, L" · ");
                if (idxs.size() > 5) body.append(L" · …");
                m.body = body;
                m.feedId = first.feedId;
                m.suppressPopup = suppress;
                messages.push_back(std::move(m));
            } else {
                size_t cap = std::min<size_t>(idxs.size(), first.maxNew ? first.maxNew : 5);
                for (size_t k = 0; k < cap; ++k) {
                    const PendingItem& it = pending[idxs[k]];
                    NotifyMessage m;
                    m.title = it.titlePrefix + it.title;
                    m.body = it.feedName;
                    if (global.show_summary && !it.summary.empty()) {
                        m.body.append(L" · ").append(TrimForSummary(it.summary, 60));
                    }
                    m.launch = it.link;
                    m.feedId = it.feedId;
                    m.suppressPopup = suppress;
                    messages.push_back(std::move(m));
                }
            }
        }
        if (messages.size() > global.merge_global_max) {
            NotifyMessage merged;
            merged.title = Format(L"WinMsgRSS：%zu 个源更新", feedWithNews);
            merged.body = Join(globalParts, L" / ");
            merged.feedId = 0;  // 合并通知点击无动作（需求 9.3）
            merged.suppressPopup =
                global.quiet_policy == static_cast<u8>(QuietPolicy::Suppress);
            messages.assign(1, std::move(merged));
        }
        toastCount = static_cast<u32>(messages.size());

        // 所有新条目（含被合并、被 max_new_per_poll 截断的）都进历史（需求 9.3）
        std::vector<HistoryItem> histItems;
        histItems.reserve(pending.size());
        for (const auto& p : pending) {
            HistoryItem h;
            h.feed_id = p.feedId;
            h.feed_name = p.feedName;
            h.title = p.title;
            h.link = p.link;
            h.guid = p.guid;
            histItems.push_back(std::move(h));
        }
        u64 batchId = hist_.AppendBatch(NowFileTime(), toastCount, std::move(histItems));
        std::wstring herr;
        if (!hist_.Save(herr))
            LogF(LogLevel::Warn, L"history", L"保存历史失败：%ls", herr.c_str());

        if (!messages.empty()) {
            std::wstring nerr;
            if (!ShowToasts(messages, global.notify_expire_sec, nerr))
                LogF(LogLevel::Warn, L"notify", L"%ls", nerr.c_str());
        }
        LogF(LogLevel::Info, L"batch", L"批次 #%llu：%zu 个源、%zu 条入库、%u 条通知",
             static_cast<unsigned long long>(batchId), feedWithNews, pending.size(),
             toastCount);
    }

    std::wstring saveErr;
    if (!cfg_.Save(saveErr))
        LogF(LogLevel::Warn, L"config", L"保存配置失败：%ls", saveErr.c_str());

    // 需求 11.2：每次批次一行摘要
    LogF(LogLevel::Info, L"batch", L"批次结束：源 %zu，成功 %u，304 %u，失败 %u，新条目 %zu，"
                                  L"耗时 %llu ms",
         plans.size(), okCount, notModifiedCount, failCount, pending.size(),
         static_cast<unsigned long long>(::GetTickCount64() - batchStart));
}

void App::SaveAll() {
    std::lock_guard<std::recursive_mutex> lock(state_);
    std::wstring err;
    if (cfg_.IsOpen() && !cfg_.Save(err))
        LogF(LogLevel::Warn, L"config", L"保存配置失败：%ls", err.c_str());
    if (hist_.IsOpen() && !hist_.Save(err))
        LogF(LogLevel::Warn, L"history", L"保存历史失败：%ls", err.c_str());
}

void App::Shutdown() {
    SaveAll();
    // 先停管道线程，确保之后没人再碰 cfg_/hist_（否则会出现 use-after-close）
    bool clean = server_.Stop();
    if (!clean)
        LogF(LogLevel::Warn, L"ipc", L"管道线程未在 5 秒内退出，跳过关闭数据文件");
    if (hwnd_) {
        ::DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
    if (timer_) {
        ::CloseHandle(timer_);
        timer_ = nullptr;
    }
    if (stopEvent_) {
        ::CloseHandle(stopEvent_);
        stopEvent_ = nullptr;
    }
    if (wakeEvent_) {
        ::CloseHandle(wakeEvent_);
        wakeEvent_ = nullptr;
    }
    if (clean) {
        hist_.Close();
        cfg_.Close();
    } else {
        // 管道线程还在用数据文件：故意不关句柄，让进程退出时由系统回收，
        // 否则析构函数会在另一线程仍在读 cfg_ 时把句柄关掉（use-after-close）。
        hist_.Abandon();
        cfg_.Abandon();
    }
    LogF(LogLevel::Info, L"main", L"运行者退出");
    Logger::Get().Close();
    if (mutex_) {
        ::ReleaseMutex(mutex_);
        ::CloseHandle(mutex_);
        mutex_ = nullptr;
    }
}

void App::ReportFatal(std::wstring_view text) {
    // 弹窗前必须已释放全部句柄/管道/互斥（需求 3.5）
    Shutdown();
    if (Console console; console.Init(true) && console.HasConsole()) {
        console.WriteLine(text);
        return;
    }
    ::MessageBoxW(nullptr, std::wstring(text).c_str(), L"WinMsgRSS", MB_OK | MB_ICONERROR);
}

}  // namespace wmr
