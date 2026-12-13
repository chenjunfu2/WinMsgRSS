// Fetch.h —— WinHTTP 抓取（需求 7）。
//
// 每批次新建一次 HttpSession（WinHttpOpen），让用户中途开关代理软件立即生效（需求 7.1）。
// 这里集中了需求 7.5 列出的四个坑：
//   1. 默认不跟随 30x → 必须 WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS
//   2. 开启解压后 WinHTTP 自动加 Accept-Encoding 并剥掉 Content-Length
//      → 限额只能靠读取循环累计字节
//   3. WinHttpSetTimeouts 只约束单次 socket 操作，每源 timeout_ms 必须自己做整体 deadline
//   4. Basic 认证用 WinHttpSetCredentials
#pragma once

#include <windows.h>

#include <string>
#include <utility>
#include <vector>

#include "Config.h"

namespace wmr {

struct FetchRequest {
    std::wstring url;
    std::wstring etag;          // 条件请求：If-None-Match
    std::wstring lastModified;  // 条件请求：If-Modified-Since
    u32 timeoutMs = 15000;      // 整体 deadline（见实现里的坑注释）
    u32 maxBytes = 2097152;     // 解压后累计上限
    u8 authType = 0;            // 0=none 1=basic
    std::wstring authUser;
    std::wstring authPass;
    std::vector<std::pair<std::wstring, std::wstring>> headers;
};

struct FetchResult {
    bool ok = false;
    bool notModified = false;   // 304
    u32 httpStatus = 0;
    std::string body;           // 原始字节（编码嗅探交给 Parse）
    std::wstring etag;
    std::wstring lastModified;
    std::wstring contentType;
    std::wstring error;         // 失败原因（含 WinHTTP 错误码）
    DWORD winhttpError = 0;
    u64 elapsedMs = 0;
};

// 一个批次的 HTTP 会话。析构时自动关闭 WinHttpOpen 句柄。
class HttpSession {
public:
    HttpSession() = default;
    ~HttpSession();
    HttpSession(const HttpSession&) = delete;
    HttpSession& operator=(const HttpSession&) = delete;

    // 按全局配置的 proxy_mode 打开（auto/manual/direct，需求 7.3）
    bool Open(const GlobalConf& global, std::wstring& err);
    void Close();
    bool IsOpen() const { return session_ != nullptr; }

    FetchResult Fetch(const FetchRequest& req) const;

private:
    void* session_ = nullptr;  // HINTERNET，避免头文件泄漏 winhttp.h
};

// 由源配置 + STAT + 全局配置构造一次请求（条件头、超时、认证、自定义头）
FetchRequest MakeFetchRequest(const FeedConfig& feed, const FeedStat* stat,
                              const GlobalConf& global);

// 供 status 命令展示"当前系统代理"（需求 7.3，只展示不强制设置）
std::wstring DescribeSystemProxy();

}  // namespace wmr
