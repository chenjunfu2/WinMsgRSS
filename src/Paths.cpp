#include "Paths.h"

#include <windows.h>

#include "Util.h"

namespace wmr {

Paths::Paths() {
    exePath = ExePath();
    exeDir = ExeDir();
    config = JoinPath(exeDir, L"config.dat");
    configBak = JoinPath(exeDir, L"config.bak");
    history = JoinPath(exeDir, L"history.dat");
    historyBak = JoinPath(exeDir, L"history.bak");
    logDir = JoinPath(exeDir, L"logs");
    logFile = JoinPath(logDir, L"WinMsgRSS.log");
}

const Paths& Paths::Get() {
    static Paths p;
    return p;
}

std::wstring Paths::MutexName() const {
    // 需求 3.2 写的是 Local\WinMsgRSS.run；需求 13.5 要求名字带 SID 哈希。
    // 二者取并：Local\ 已按会话隔离，再加 SID 哈希覆盖"同一会话里不同用户"的极端情况。
    return L"Local\\WinMsgRSS.run." + UserSidHash();
}

std::wstring Paths::PipeName() const {
    return L"\\\\.\\pipe\\WinMsgRSS-" + UserSidHash();
}

std::wstring Paths::CorruptName(const std::wstring& path) const {
    SYSTEMTIME st;
    ::GetLocalTime(&st);
    return path + Format(L".corrupt-%04d%02d%02d-%02d%02d%02d", st.wYear, st.wMonth,
                         st.wDay, st.wHour, st.wMinute, st.wSecond);
}

}  // namespace wmr
