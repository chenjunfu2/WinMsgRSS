// App.h —— 运行者主循环与生命周期（需求 3.3 / 6）。
//
// 骨架沿用用户参考实现的风格：单线程主循环 + 隐藏顶层窗口 + 互斥 + 广播消息；
// 网络抓取在批次的临时线程里做，主循环始终阻塞在内核等待上（空闲 CPU ≈ 0）。
#pragma once

#include <windows.h>

#include <atomic>
#include <mutex>
#include <string>

#include "Commands.h"
#include "Config.h"
#include "History.h"
#include "Ipc.h"
#include "Log.h"

namespace wmr {

struct RunnerOptions {
    bool dumpEnabled = false;
    bool hasLogLevelOverride = false;
    LogLevel logLevelOverride = LogLevel::Info;
};

class App {
public:
    App() = default;
    ~App();
    App(const App&) = delete;
    App& operator=(const App&) = delete;

    int Run(const RunnerOptions& options);

private:
    static LRESULT CALLBACK WndProc(HWND, UINT, WPARAM, LPARAM);
    LRESULT HandleMessage(HWND, UINT, WPARAM, LPARAM);

    bool InitWindow();
    bool InitTimerAndEvents();
    bool StartServer();
    void MainLoop();
    void RunBatch(bool catchupAll);
    void SaveAll();
    void Shutdown();
    void ReportFatal(std::wstring_view text);

    RunnerOptions opts_;
    HANDLE mutex_ = nullptr;
    ConfigStore cfg_;
    HistoryStore hist_;
    ipc::Server server_;
    HWND hwnd_ = nullptr;
    HANDLE timer_ = nullptr;
    HANDLE stopEvent_ = nullptr;
    HANDLE wakeEvent_ = nullptr;
    std::atomic<bool> stop_{false};
    std::atomic<bool> catchup_{false};
    std::atomic<i64> nextWake_{0};
    std::recursive_mutex state_;  // 守护 cfg_ / hist_（管道线程与主循环共用）
    u32 pid_ = 0;
    i64 startUnix_ = 0;
    std::wstring startupNotice_;
};

}  // namespace wmr
