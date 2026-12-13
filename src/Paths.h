// Paths.h —— 全部落盘路径的唯一来源（需求 4.1）。
//
// 硬约束：一律基于 exe 所在目录（GetModuleFileNameW 取父目录），
// 不能用工作目录，也不能用 %LOCALAPPDATA%（用户要求真便携）。
#pragma once

#include <string>

namespace wmr {

struct Paths {
    std::wstring exePath;
    std::wstring exeDir;
    std::wstring config;       // <exe>\config.dat
    std::wstring configBak;    // <exe>\config.bak
    std::wstring history;      // <exe>\history.dat
    std::wstring historyBak;   // <exe>\history.bak
    std::wstring logDir;       // <exe>\logs
    std::wstring logFile;      // <exe>\logs\WinMsgRSS.log

    static const Paths& Get();

    // 互斥名与管道名都带当前用户 SID 的哈希，保证多用户各自一份（需求 13.5）。
    std::wstring MutexName() const;    // Local\WinMsgRSS.run.<sidhash>
    std::wstring PipeName() const;     // \\.\pipe\WinMsgRSS-<sidhash>

    // 损坏文件改名目标：<path>.corrupt-<yyyyMMdd-HHmmss>
    std::wstring CorruptName(const std::wstring& path) const;

private:
    Paths();
};

}  // namespace wmr
