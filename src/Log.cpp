#include "Log.h"

#include <dbghelp.h>

#include <cstdio>

#include "Paths.h"

#pragma comment(lib, "dbghelp.lib")

namespace wmr {

bool ParseLogLevel(std::wstring_view s, LogLevel& out) {
    std::wstring t = ToLower(Trim(s));
    if (t == L"err" || t == L"error") {
        out = LogLevel::Err;
        return true;
    }
    if (t == L"warn" || t == L"warning") {
        out = LogLevel::Warn;
        return true;
    }
    if (t == L"info") {
        out = LogLevel::Info;
        return true;
    }
    // 需求 11.1：all 是 debug 的别名（等价写法）。
    if (t == L"debug" || t == L"all") {
        out = LogLevel::Debug;
        return true;
    }
    return false;
}

const wchar_t* LogLevelName(LogLevel l) {
    switch (l) {
        case LogLevel::Err:
            return L"err";
        case LogLevel::Warn:
            return L"warn";
        case LogLevel::Info:
            return L"info";
        case LogLevel::Debug:
            return L"debug";
    }
    return L"info";
}

Logger& Logger::Get() {
    static Logger logger;
    return logger;
}

bool Logger::Open(const Paths& paths, u32 maxBytes, u8 maxFiles, LogLevel level,
                  std::wstring& err) {
    std::lock_guard<std::mutex> lock(mu_);
    // 注意：这里不能调 Close()——它也要拿 mu_（std::mutex 非递归），会自锁死。
    if (h_ != INVALID_HANDLE_VALUE) {
        ::CloseHandle(h_);
        h_ = INVALID_HANDLE_VALUE;
        written_ = 0;
    }
    path_ = paths.logFile;
    maxBytes_ = maxBytes ? maxBytes : 1048576;
    maxFiles_ = maxFiles;
    level_.store(static_cast<int>(level));
    return OpenLocked(err);
}

bool Logger::OpenLocked(std::wstring& err) {
    if (!EnsureDir(Paths::Get().logDir)) {
        err = L"无法创建日志目录：" + Paths::Get().logDir;
        return false;
    }
    // FILE_APPEND_DATA：即使别处也打开了日志，追加写也不会互相覆盖。
    h_ = ::CreateFileW(path_.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                       nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h_ == INVALID_HANDLE_VALUE) {
        err = Format(L"无法打开日志文件（错误 %lu）：%ls", ::GetLastError(), path_.c_str());
        return false;
    }
    LARGE_INTEGER size{};
    written_ = ::GetFileSizeEx(h_, &size) ? static_cast<u32>(size.QuadPart) : 0;
    return true;
}

void Logger::Close() {
    std::lock_guard<std::mutex> lock(mu_);
    if (h_ != INVALID_HANDLE_VALUE) {
        ::CloseHandle(h_);
        h_ = INVALID_HANDLE_VALUE;
    }
    written_ = 0;
}

void Logger::Configure(u32 maxBytes, u8 maxFiles) {
    std::lock_guard<std::mutex> lock(mu_);
    maxBytes_ = maxBytes ? maxBytes : 1048576;
    maxFiles_ = maxFiles;
}

void Logger::RotateLocked() {
    ::CloseHandle(h_);
    h_ = INVALID_HANDLE_VALUE;
    // log.N 删除 → log.N-1 改名到 log.N → … → log 改名到 log.1 → 新建 log
    if (maxFiles_ == 0) {
        ::DeleteFileW(path_.c_str());
    } else {
        std::wstring last = Format(L"%ls.%u", path_.c_str(), maxFiles_);
        ::DeleteFileW(last.c_str());
        for (int i = static_cast<int>(maxFiles_) - 1; i >= 1; --i) {
            std::wstring from = Format(L"%ls.%d", path_.c_str(), i);
            std::wstring to = Format(L"%ls.%d", path_.c_str(), i + 1);
            ::MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING);
        }
        std::wstring first = path_ + L".1";
        ::MoveFileExW(path_.c_str(), first.c_str(), MOVEFILE_REPLACE_EXISTING);
    }
    std::wstring ignored;
    OpenLocked(ignored);
}

void Logger::Write(LogLevel l, std::wstring_view tag, std::wstring_view msg) {
    if (l > Level()) return;
    std::lock_guard<std::mutex> lock(mu_);
    if (h_ == INVALID_HANDLE_VALUE) return;
    if (l > Level()) return;

    std::wstring line = FormatLocalNowMs();
    line.append(L" [");
    line.append(LogLevelName(l));
    // 级别名左对齐到 5 列，日志列才能对齐
    size_t nameLen = std::wcslen(LogLevelName(l));
    if (nameLen < 5) line.append(5 - nameLen, L' ');
    line.append(L"] [");
    line.append(tag);
    line.append(L"] ");
    line.append(msg);
    line.append(L"\r\n");
    std::string utf8 = WideToUtf8(line);

    DWORD wrote = 0;
    if (::WriteFile(h_, utf8.data(), static_cast<DWORD>(utf8.size()), &wrote, nullptr)) {
        written_ += wrote;
    }
    if (written_ >= maxBytes_) {
        // 轮转失败也不能让写日志炸掉：OpenLocked 内部已吞掉错误。
        RotateLocked();
    }
}

void LogF(LogLevel l, std::wstring_view tag, const wchar_t* fmt, ...) {
    Logger& logger = Logger::Get();
    if (!logger.IsOpen() || l > logger.Level()) return;
    va_list ap;
    va_start(ap, fmt);
    std::wstring msg = FormatV(fmt, ap);
    va_end(ap);
    logger.Write(l, tag, msg);
}

// ================================================================ 崩溃处理

namespace {

// 崩溃处理器里堆不可信（需求 11.3）：所有状态在安装时准备好，
// 处理器内只做整数转换 + WriteFile。
HANDLE g_crashLog = INVALID_HANDLE_VALUE;
wchar_t g_dumpDir[MAX_PATH] = {};
volatile LONG g_dumpEnabled = 0;

char* AppendHex(char* p, unsigned long long v, int digits) {
    static const char kDigits[] = "0123456789ABCDEF";
    for (int i = digits - 1; i >= 0; --i) {
        p[i] = kDigits[v & 0xF];
        v >>= 4;
    }
    return p + digits;
}

char* AppendStr(char* p, const char* s) {
    while (*s) *p++ = *s++;
    return p;
}

void WriteMiniDump(EXCEPTION_POINTERS* ep) {
    if (g_dumpDir[0] == 0) return;
    SYSTEMTIME st;
    ::GetLocalTime(&st);
    wchar_t path[MAX_PATH + 64];
    int n = ::_snwprintf_s(path, _countof(path), _TRUNCATE, L"%ls\\crash-%04d%02d%02d-%02d%02d%02d-%03d.dmp",
                           g_dumpDir, st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute,
                           st.wSecond, st.wMilliseconds);
    if (n <= 0) return;
    HANDLE h = ::CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                             FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return;
    MINIDUMP_EXCEPTION_INFORMATION info{};
    info.ThreadId = ::GetCurrentThreadId();
    info.ExceptionPointers = ep;
    info.ClientPointers = FALSE;
    ::MiniDumpWriteDump(::GetCurrentProcess(), ::GetCurrentProcessId(), h,
                        MiniDumpNormal, &info, nullptr, nullptr);
    ::CloseHandle(h);
}

LONG WINAPI CrashFilter(EXCEPTION_POINTERS* ep) {
    if (::InterlockedCompareExchange(&g_dumpEnabled, 0, 0) != 0) WriteMiniDump(ep);

    if (g_crashLog != INVALID_HANDLE_VALUE) {
        // 固定缓冲，无 CRT 格式化、无分配。
        char line[128];
        char* p = line;
        p = AppendStr(p, "CRASH code=0x");
        unsigned long long code = 0;
        unsigned long long addr = 0;
        if (ep && ep->ExceptionRecord) {
            code = static_cast<unsigned long long>(ep->ExceptionRecord->ExceptionCode);
            addr = reinterpret_cast<unsigned long long>(ep->ExceptionRecord->ExceptionAddress);
        } else {
            code = static_cast<unsigned long long>(::GetLastError());
        }
        p = AppendHex(p, code, 8);
        p = AppendStr(p, " addr=0x");
        p = AppendHex(p, addr, 16);
        p = AppendStr(p, "\r\n");
        DWORD wrote = 0;
        ::WriteFile(g_crashLog, line, static_cast<DWORD>(p - line), &wrote, nullptr);
        ::FlushFileBuffers(g_crashLog);
    }
    return EXCEPTION_EXECUTE_HANDLER;
}

}  // namespace

void InstallCrashHandler(const Paths& paths, bool dumpEnabled) {
    // 独立句柄：即使日志还没打开（启动早期崩溃）也要能落一行。
    // 必须带 FILE_SHARE_DELETE：日志轮转要重命名这个文件，否则轮转永远失败、日志无限增长。
    g_crashLog = ::CreateFileW(paths.logFile.c_str(), FILE_APPEND_DATA,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (dumpEnabled) {
        ::wcsncpy_s(g_dumpDir, paths.logDir.c_str(), _TRUNCATE);
        ::InterlockedExchange(&g_dumpEnabled, 1);
    }
    ::SetUnhandledExceptionFilter(CrashFilter);
}

}  // namespace wmr
