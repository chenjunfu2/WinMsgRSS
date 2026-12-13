// Commands.h —— 命令处理器（需求 10）。
//
// 这份实现被"本地文件模式"和"运行者管道模式"共用：运行者把客户端发来的原始
// 命令行交给 ExecuteCommand，再把返回的文本回传。因此命令层不碰控制台 I/O，
// 也不区分自己跑在哪个进程里（除了 add 的首抓提示和 stop 的语义）。
#pragma once

#include <functional>
#include <string>

#include "Config.h"
#include "History.h"
#include "Ipc.h"  // ExecResult
#include "Util.h"

namespace wmr {

struct RunnerState {
    bool running = false;
    u32 pid = 0;
    i64 startUnix = 0;
    i64 nextWakeUnix = 0;
};

struct CommandEnv {
    ConfigStore* cfg = nullptr;
    HistoryStore* hist = nullptr;  // 可能为空（历史文件打不开时仍允许 list/status）
    bool isRunner = false;
    RunnerState runner;
    // 本地模式下 --unread 只读不推进（需求 10.4）；运行者模式正常推进。
    bool historyWritable = true;
    std::function<void()> requestStop;  // runner：收到 stop 命令
    std::function<void()> requestWake;  // runner：配置变化后重算调度
};

// 执行一条命令（不含 exe 名），返回退出码与已渲染文本。
ExecResult ExecuteCommand(std::wstring_view line, CommandEnv& env);

std::wstring GeneralHelp();
std::wstring CommandUsage(std::wstring_view cmd);
std::wstring VersionString();

}  // namespace wmr
