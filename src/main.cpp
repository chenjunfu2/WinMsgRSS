// main.cpp —— 入口、命令行解析、角色分派（需求 3.1 / 10.1）。
//
// 硬约束：角色由命令行决定，绝不因为"当前没有运行者"就变成运行者。
// 否则 `WinMsgRSS add ...` 会变成常驻进程把终端卡死。
#include <windows.h>

#include <string>
#include <vector>

#include "App.h"
#include "Commands.h"
#include "Console.h"
#include "Ipc.h"
#include "Log.h"
#include "Notify.h"
#include "Paths.h"
#include "Util.h"

namespace {

using namespace wmr;

bool RunnerExists(const std::wstring& mutexName) {
    HANDLE m = ::OpenMutexW(SYNCHRONIZE, FALSE, mutexName.c_str());
    if (!m) return false;
    ::CloseHandle(m);
    return true;
}

// 只在 stop 之后等运行者释放互斥时使用：Windows 没有"等互斥消失"的等待原语，
// 只能短间隔轮询（不参与调度，不影响空闲 CPU 的要求）。
bool WaitMutexGone(const std::wstring& mutexName, u32 timeoutMs) {
    u64 start = ::GetTickCount64();
    for (;;) {
        if (!RunnerExists(mutexName)) return true;
        if (::GetTickCount64() - start >= timeoutMs) return false;
        ::Sleep(50);
    }
}

// 本地文件模式：每条命令独占打开配置/历史，用完立即关闭（需求 3.4）。
ExecResult RunLocalCommand(const std::wstring& line) {
    ConfigStore cfg;
    std::wstring err;
    OpenStatus status = cfg.Open(err);
    if (status == OpenStatus::SharingViolation) {
        return ExecResult{3, err + L"\n（另一个客户端正在使用配置，请稍后重试）"};
    }
    if (status == OpenStatus::VersionTooNew) return ExecResult{4, err};
    if (status != OpenStatus::Ok) return ExecResult{1, err};

    HistoryStore hist;
    std::wstring histErr;
    OpenStatus histStatus = hist.Open(histErr);
    if (histStatus == OpenStatus::SharingViolation)
        return ExecResult{3, histErr + L"\n（另一个客户端正在使用历史文件，请稍后重试）"};

    CommandEnv env;
    env.cfg = &cfg;
    env.hist = histStatus == OpenStatus::Ok ? &hist : nullptr;
    env.isRunner = false;
    // 需求 10.4：无运行者时 --unread 不推进指针
    env.historyWritable = false;
    // 历史打不开不影响 list/status/add 之类命令；需要历史的命令自己会报错
    return ExecuteCommand(line, env);
}

std::wstring FirstToken(std::wstring_view line) {
    auto args = SplitCommandLine(line);
    if (args.empty()) return {};
    return ToLower(args.front());
}

void PrintResult(Console& console, const ExecResult& result) {
    if (result.out.empty()) return;
    console.Write(result.out);
    if (result.out.back() != L'\n') console.WriteLine();
}

}  // namespace

int APIENTRY wWinMain(_In_ HINSTANCE, _In_opt_ HINSTANCE, _In_ LPWSTR, _In_ int) {
    std::vector<std::wstring> raw = SplitCommandLine(::GetCommandLineW());
    if (!raw.empty()) raw.erase(raw.begin());

    bool run = false;
    bool dump = false;
    bool uninstall = false;
    bool wantsHelp = false;
    bool wantsVersion = false;
    bool hasLogLevel = false;
    LogLevel logLevel = LogLevel::Info;
    bool argError = false;
    std::wstring argErrorText;

    size_t i = 0;
    for (; i < raw.size(); ++i) {
        const std::wstring& a = raw[i];
        if (a == L"--run") {
            run = true;
        } else if (a == L"--dump") {
            dump = true;
        } else if (a == L"--uninstall") {
            uninstall = true;
        } else if (a == L"--version" || a == L"-v") {
            wantsVersion = true;
        } else if (a == L"--help" || a == L"-h") {
            wantsHelp = true;
        } else if (a == L"--loglevel" || a == L"-loglevel" ||
                   StartsWith(a, L"--loglevel=")) {
            std::wstring value;
            if (a.find(L'=') != std::wstring::npos) {
                value = a.substr(a.find(L'=') + 1);
            } else {
                if (i + 1 >= raw.size()) {
                    argError = true;
                    argErrorText = L"--loglevel 缺少值（err|warn|info|debug|all）";
                    break;
                }
                value = raw[++i];
            }
            // 需求 11.1：级别是包含关系，不支持 '+' 拼接
            if (value.find(L'+') != std::wstring::npos ||
                !ParseLogLevel(value, logLevel)) {
                argError = true;
                argErrorText = Format(L"无效的 --loglevel 值：%ls\n用法：--loglevel err|warn|info|debug|all",
                                      value.c_str());
                break;
            }
            hasLogLevel = true;
        } else if (!a.empty() && a[0] == L'-') {
            argError = true;
            argErrorText = Format(L"未知的全局选项：%ls\n\n%ls", a.c_str(),
                                  GeneralHelp().c_str());
            break;
        } else {
            break;  // 开始是子命令，后面全部原样保留
        }
    }
    std::vector<std::wstring> command(raw.begin() + static_cast<ptrdiff_t>(i), raw.end());

    const Paths& paths = Paths::Get();

    // --version / --help / --uninstall 是客户端路径：允许双击自建控制台
    if (wantsVersion || wantsHelp || uninstall || argError) {
        Console console;
        console.Init(false);
        if (argError) {
            console.WriteLine(argErrorText);
            console.WaitForKeyIfOwned();
            return 2;
        }
        if (wantsVersion) console.WriteLine(VersionString());
        if (wantsHelp) console.WriteLine(GeneralHelp());
        if (uninstall) {
            std::wstring err;
            bool ok = UnregisterAumid(paths, err);
            console.WriteLine(ok ? L"已清理 AUMID 注册表项与开始菜单快捷方式。"
                                 : L"清理失败：" + err);
            if (!ok) {
                console.WaitForKeyIfOwned();
                return 1;
            }
        }
        console.WaitForKeyIfOwned();
        return 0;
    }

    if (run && !command.empty()) {
        Console console;
        console.Init(false);
        console.WriteLine(L"--run 不能与子命令同时使用。");
        console.WriteLine(GeneralHelp());
        console.WaitForKeyIfOwned();
        return 2;
    }
    if (!run && (hasLogLevel || dump)) {
        Console console;
        console.Init(false);
        console.WriteLine(L"--loglevel / --dump 只在 --run 下有效。");
        console.WriteLine(L"用法：WinMsgRSS --run [--loglevel err|warn|info|debug|all] [--dump]");
        console.WaitForKeyIfOwned();
        return 2;
    }

    if (run) {
        App app;
        RunnerOptions options;
        options.dumpEnabled = dump;
        options.hasLogLevelOverride = hasLogLevel;
        options.logLevelOverride = logLevel;
        return app.Run(options);
    }

    // ---------------- 客户端 ----------------
    Console console;
    console.Init(false);  // 双击场景会 AllocConsole（isRunner=false）

    const std::wstring mutexName = paths.MutexName();
    const std::wstring pipeName = paths.PipeName();

    if (!command.empty()) {
        std::wstring line = Join(command, L" ");
        std::wstring first = FirstToken(line);
        ExecResult result;
        if (RunnerExists(mutexName)) {
            ipc::Client client;
            std::wstring err;
            if (!client.Connect(pipeName, 2000, err)) {
                PrintResult(console, ExecResult{6, L"运行者存在但管道不可用：" + err});
                return 6;
            }
            if (first == L"stop") {
                if (!client.RequestStop(10000, err)) {
                    PrintResult(console, ExecResult{6, L"停止失败：" + err});
                    return 6;
                }
                if (!WaitMutexGone(mutexName, 5000)) {
                    PrintResult(console, ExecResult{1, L"停止超时：运行者仍在运行"});
                    return 1;
                }
                PrintResult(console, ExecResult{0, L"已停止"});
                return 0;
            }
            u32 timeout = first == L"history" ? 60000 : 30000;
            if (!client.Exec(line, timeout, result, err)) {
                PrintResult(console, ExecResult{7, L"命令执行失败：" + err});
                return 7;
            }
        } else {
            if (first == L"stop") {
                PrintResult(console, ExecResult{0, L"当前无运行实例"});
                return 0;
            }
            result = RunLocalCommand(line);
        }
        PrintResult(console, result);
        return result.code;
    }

    // REPL：启动时探测一次角色并绑定，之后每条命令前复核（需求 3.7 / 10.5）
    bool pipeMode = RunnerExists(mutexName);
    ipc::Client client;
    std::wstring banner = VersionString();
    banner.append(L"\n");
    banner.append(pipeMode ? L"运行者：运行中（管道模式）"
                           : L"当前无运行实例（本地文件模式）");
    banner.append(L"\n输入 help 查看命令，exit 退出。");

    console.RunRepl(banner, [&](const std::wstring& line) -> bool {
        std::wstring trimmed = Trim(line);
        if (trimmed.empty()) return true;
        std::wstring first = FirstToken(trimmed);
        if (first == L"exit" || first == L"quit") return false;

        bool nowRunner = RunnerExists(mutexName);
        if (nowRunner && !pipeMode) {
            console.WriteLine(L"检测到运行者已启动，切换到管道模式。");
            pipeMode = true;
            client.Close();
        } else if (!nowRunner && pipeMode) {
            console.WriteLine(L"运行者已退出，切换到本地文件模式。");
            pipeMode = false;
            client.Close();
        }

        if (pipeMode) {
            std::wstring err;
            if (!client.IsOpen() && !client.Connect(pipeName, 2000, err)) {
                console.WriteLine(L"运行者存在但管道不可用：" + err);
                return true;
            }
            if (first == L"stop") {
                if (!client.RequestStop(10000, err)) {
                    console.WriteLine(L"停止失败：" + err);
                    client.Close();
                    return true;
                }
                if (WaitMutexGone(mutexName, 5000)) {
                    console.WriteLine(L"已停止");
                    pipeMode = false;
                    client.Close();
                } else {
                    console.WriteLine(L"停止超时：运行者仍在运行");
                }
                return true;
            }
            ExecResult result;
            u32 timeout = first == L"history" ? 60000 : 30000;
            if (!client.Exec(trimmed, timeout, result, err)) {
                console.WriteLine(L"命令执行失败：" + err);
                client.Close();
                return true;
            }
            PrintResult(console, result);
        } else {
            if (first == L"stop") {
                console.WriteLine(L"当前无运行实例");
                return true;
            }
            PrintResult(console, RunLocalCommand(trimmed));
        }
        return true;
    });

    console.WaitForKeyIfOwned();
    return 0;
}
