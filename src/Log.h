// Log.h —— 运行者日志（需求 11）。
//
// 级别是阈值语义：指定一个级别，记录"该级别及更严重"的全部日志。
// 只有 --run 会打开日志文件；查询模式不写任何日志（需求 4.1 / 11.1）。
#pragma once

#include <windows.h>

#include <atomic>
#include <mutex>
#include <string>

#include "Paths.h"
#include "Util.h"

namespace wmr {

enum class LogLevel : u8 { Err = 0, Warn = 1, Info = 2, Debug = 3 };

// 解析 err/warn/info/debug/all（all = debug 别名）。不支持 '+' 拼接。
bool ParseLogLevel(std::wstring_view s, LogLevel& out);
const wchar_t* LogLevelName(LogLevel l);  // "err" / "warn" / "info" / "debug"

class Logger {
public:
    static Logger& Get();

    bool Open(const Paths& paths, u32 maxBytes, u8 maxFiles, LogLevel level,
              std::wstring& err);
    void Close();
    bool IsOpen() const { return h_ != INVALID_HANDLE_VALUE; }

    void SetLevel(LogLevel l) { level_.store(static_cast<int>(l)); }
    LogLevel Level() const { return static_cast<LogLevel>(level_.load()); }
    void Configure(u32 maxBytes, u8 maxFiles);

    void Write(LogLevel l, std::wstring_view tag, std::wstring_view msg);

    // 崩溃处理器用：不加锁、不格式化，拿句柄裸写。
    HANDLE RawHandle() const { return h_; }

private:
    Logger() = default;
    void RotateLocked();
    bool OpenLocked(std::wstring& err);

    std::mutex mu_;
    HANDLE h_ = INVALID_HANDLE_VALUE;
    std::wstring path_;
    u32 maxBytes_ = 1048576;
    u32 written_ = 0;
    u8 maxFiles_ = 4;
    std::atomic<int> level_{static_cast<int>(LogLevel::Info)};
};

// 便捷入口：未打开日志时立即返回，避免查询模式产生任何 I/O。
void LogF(LogLevel l, std::wstring_view tag, const wchar_t* fmt, ...);

// 安装崩溃处理器（需求 11.3）：默认只写一行日志，--dump 时额外生成 minidump。
void InstallCrashHandler(const Paths& paths, bool dumpEnabled);

}  // namespace wmr
