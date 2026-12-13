#include "Fetch.h"

#include <winhttp.h>

#include <algorithm>
#include <memory>

#pragma comment(lib, "winhttp.lib")

namespace wmr {

namespace {

struct HandleCloser {
    void operator()(HINTERNET h) const {
        if (h) ::WinHttpCloseHandle(h);
    }
};
using HttpHandle = std::unique_ptr<void, HandleCloser>;

std::wstring WinHttpErrorText(DWORD code) {
    switch (code) {
        case ERROR_WINHTTP_TIMEOUT:
            return L"超时";
        case ERROR_WINHTTP_NAME_NOT_RESOLVED:
            return L"域名解析失败";
        case ERROR_WINHTTP_CANNOT_CONNECT:
            return L"无法连接服务器";
        case ERROR_WINHTTP_CONNECTION_ERROR:
            return L"连接被中断";
        case ERROR_WINHTTP_SECURE_FAILURE:
            return L"TLS/证书校验失败";
        case ERROR_WINHTTP_INVALID_URL:
            return L"URL 无效";
        case ERROR_WINHTTP_UNRECOGNIZED_SCHEME:
            return L"不支持的协议（仅 http/https）";
        case ERROR_WINHTTP_INVALID_SERVER_RESPONSE:
            return L"服务器响应无效";
        case ERROR_WINHTTP_HEADER_NOT_FOUND:
            return L"响应头缺失";
        case ERROR_WINHTTP_RESEND_REQUEST:
            return L"请求需要重发";
        case ERROR_WINHTTP_CLIENT_AUTH_CERT_NEEDED:
            return L"服务器要求客户端证书";
        case ERROR_WINHTTP_CHUNKED_ENCODING_HEADER_SIZE_OVERFLOW:
        case ERROR_WINHTTP_HEADER_SIZE_OVERFLOW:
            return L"响应头过大";
        default:
            break;
    }
    wchar_t buf[512];
    DWORD n = ::FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                               nullptr, code, 0, buf, _countof(buf), nullptr);
    if (n > 0) {
        std::wstring text(buf, n);
        while (!text.empty() && (text.back() == L'\r' || text.back() == L'\n'))
            text.pop_back();
        return text;
    }
    // 部分 WinHTTP 错误码没有系统消息，直接给码
    return Format(L"WinHTTP 错误 %lu", code);
}

std::wstring QueryHeader(HINTERNET request, LPCWSTR name) {
    DWORD len = 0;
    ::SetLastError(0);
    ::WinHttpQueryHeaders(request, WINHTTP_QUERY_CUSTOM, name, WINHTTP_NO_OUTPUT_BUFFER,
                          &len, WINHTTP_NO_HEADER_INDEX);
    if (::GetLastError() != ERROR_INSUFFICIENT_BUFFER || len == 0) return {};
    std::wstring buf(len / sizeof(wchar_t) + 1, L'\0');
    if (!::WinHttpQueryHeaders(request, WINHTTP_QUERY_CUSTOM, name, buf.data(), &len,
                               WINHTTP_NO_HEADER_INDEX)) {
        return {};
    }
    buf.resize(::wcslen(buf.c_str()));
    return buf;
}

bool HasCrLf(std::wstring_view s) {
    return s.find(L'\r') != std::wstring_view::npos ||
           s.find(L'\n') != std::wstring_view::npos;
}

bool AddHeader(HINTERNET request, std::wstring_view name, std::wstring_view value) {
    if (name.empty() || HasCrLf(name) || HasCrLf(value)) return false;
    std::wstring line(name);
    line.append(L": ");
    line.append(value);
    return ::WinHttpAddRequestHeaders(request, line.c_str(),
                                      static_cast<DWORD>(line.size()),
                                      WINHTTP_ADDREQ_FLAG_ADD |
                                          WINHTTP_ADDREQ_FLAG_REPLACE) != FALSE;
}

// WinHTTP 的 WinHttpCrackUrl 实测不接受 ICU_ESCAPE（直接返回 87），
// 所以路径要自己转义：空格、中文、控制字符都按 UTF-8 百分号编码。
// 已存在的 '%' 保留，避免把 %20 二次编码成 %2520。
std::wstring EscapePath(std::wstring_view path) {
    std::string utf8 = WideToUtf8(path);
    std::string out;
    out.reserve(utf8.size() + 16);
    static const char* kHex = "0123456789ABCDEF";
    for (unsigned char c : utf8) {
        bool safe = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                    (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_' ||
                    c == '~' || c == '/' || c == ':' || c == '@' || c == '?' ||
                    c == '&' || c == '=' || c == ';' || c == ',' || c == '+' ||
                    c == '!' || c == '*' || c == '\'' || c == '(' || c == ')' ||
                    c == '[' || c == ']' || c == '%' || c == '#';
        if (safe) {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[c >> 4]);
            out.push_back(kHex[c & 0xF]);
        }
    }
    return Utf8ToWide(out);
}

}  // namespace

HttpSession::~HttpSession() { Close(); }

void HttpSession::Close() {
    if (session_) {
        ::WinHttpCloseHandle(static_cast<HINTERNET>(session_));
        session_ = nullptr;
    }
}

bool HttpSession::Open(const GlobalConf& global, std::wstring& err) {
    Close();
    DWORD access = WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY;
    LPCWSTR proxy = WINHTTP_NO_PROXY_NAME;
    LPCWSTR bypass = WINHTTP_NO_PROXY_BYPASS;
    std::wstring proxyUrl = global.proxy_url;
    std::wstring proxyBypass = global.proxy_bypass;

    switch (global.Proxy()) {
        case ProxyMode::Auto:
            // AUTOMATIC_PROXY 在 WinHttpOpen 时读取系统/IE 代理（含 PAC）。
            // 注意它不读 HTTP_PROXY 环境变量（需求 7.3）。
            access = WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY;
            break;
        case ProxyMode::Manual:
            access = WINHTTP_ACCESS_TYPE_NAMED_PROXY;
            if (!proxyUrl.empty()) proxy = proxyUrl.c_str();
            else access = WINHTTP_ACCESS_TYPE_NO_PROXY;  // 配了 manual 却没给地址 → 按直连
            if (!proxyBypass.empty()) bypass = proxyBypass.c_str();
            break;
        case ProxyMode::Direct:
            access = WINHTTP_ACCESS_TYPE_NO_PROXY;
            break;
    }

    std::wstring ua = global.user_agent.empty() ? L"WinMsgRSS/1.0" : global.user_agent;
    HINTERNET session = ::WinHttpOpen(ua.c_str(), access, proxy, bypass, 0);
    if (!session) {
        DWORD e = ::GetLastError();
        err = Format(L"WinHttpOpen 失败：%ls", WinHttpErrorText(e).c_str());
        return false;
    }
    session_ = session;
    return true;
}

FetchResult HttpSession::Fetch(const FetchRequest& req) const {
    FetchResult res;
    const u64 start = ::GetTickCount64();
    auto finish = [&]() {
        res.elapsedMs = ::GetTickCount64() - start;
        return res;
    };
    auto setError = [&](DWORD code, std::wstring text) {
        res.winhttpError = code;
        res.error = code ? Format(L"%ls（WinHTTP %lu）", text.c_str(), code) : std::move(text);
    };
    // 需求 7.5 第 3 条：WinHttpSetTimeouts 只约束单次 socket 操作（DNS/连接/发送/收包各一次），
    // 不是整体耗时。慢源分块接收时单次操作都很快，累计却能远超 timeout_ms，
    // 所以整个抓取过程必须按 GetTickCount64 判总体 deadline。
    auto deadlineHit = [&]() { return ::GetTickCount64() - start > req.timeoutMs; };

    if (!session_) {
        setError(0, L"HTTP 会话未打开");
        return finish();
    }
    if (req.url.empty()) {
        setError(0, L"URL 为空");
        return finish();
    }

    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    uc.dwSchemeLength = static_cast<DWORD>(-1);
    uc.dwHostNameLength = static_cast<DWORD>(-1);
    uc.dwUrlPathLength = static_cast<DWORD>(-1);
    uc.dwExtraInfoLength = static_cast<DWORD>(-1);
    if (!::WinHttpCrackUrl(req.url.c_str(), static_cast<DWORD>(req.url.size()),
                           0, &uc)) {
        DWORD e = ::GetLastError();
        setError(e, Format(L"URL 无法解析：%ls", req.url.c_str()));
        return finish();
    }
    std::wstring host(uc.lpszHostName, uc.dwHostNameLength);
    if (host.empty()) {
        setError(0, L"URL 缺少主机名");
        return finish();
    }
    std::wstring path(uc.lpszUrlPath, uc.dwUrlPathLength);
    if (uc.dwExtraInfoLength > 0)
        path.append(uc.lpszExtraInfo, uc.dwExtraInfoLength);
    if (path.empty()) path = L"/";
    path = EscapePath(path);
    const bool secure = uc.nScheme == INTERNET_SCHEME_HTTPS;

    HttpHandle connect(::WinHttpConnect(static_cast<HINTERNET>(session_), host.c_str(),
                                        uc.nPort, 0));
    if (!connect) {
        DWORD e = ::GetLastError();
        setError(e, Format(L"连接 %ls 失败", host.c_str()));
        return finish();
    }

    HttpHandle request(::WinHttpOpenRequest(connect.get(), L"GET", path.c_str(), nullptr,
                                            WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                            secure ? WINHTTP_FLAG_SECURE : 0));
    if (!request) {
        DWORD e = ::GetLastError();
        setError(e, L"创建请求失败");
        return finish();
    }

    {
        int t = static_cast<int>(std::min<u32>(req.timeoutMs, 3600000u));
        ::WinHttpSetTimeouts(request.get(), t, t, t, t);
    }

    // 坑 1（需求 7.5）：WinHTTP 5.1 起默认不跟随 30x，不设这个的话
    // cubk.cn/feed.xml → cubk.cn/feed.xml/ 这类重定向直接失败。
    {
        DWORD policy = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
        ::WinHttpSetOption(request.get(), WINHTTP_OPTION_REDIRECT_POLICY, &policy,
                           sizeof(policy));
    }
    // 坑 2（需求 7.5）：开启自动解压后 WinHTTP 自己加 Accept-Encoding 并剥掉 Content-Length，
    // 因此不要手加 Accept-Encoding，限额只能在读取循环里累计（见下）。
    {
        DWORD decomp = WINHTTP_DECOMPRESSION_FLAG_GZIP | WINHTTP_DECOMPRESSION_FLAG_DEFLATE;
        ::WinHttpSetOption(request.get(), WINHTTP_OPTION_DECOMPRESSION, &decomp,
                           sizeof(decomp));
    }

    if (!req.etag.empty()) AddHeader(request.get(), L"If-None-Match", req.etag);
    if (!req.lastModified.empty())
        AddHeader(request.get(), L"If-Modified-Since", req.lastModified);
    for (const auto& h : req.headers) AddHeader(request.get(), h.first, h.second);

    if (req.authType == 1 && !req.authUser.empty()) {
        // 坑 4：Basic 认证必须显式设到请求上；WinHTTP 收到 401 挑战后会自动重发。
        ::WinHttpSetCredentials(request.get(), WINHTTP_AUTH_TARGET_SERVER,
                                WINHTTP_AUTH_SCHEME_BASIC, req.authUser.c_str(),
                                req.authPass.c_str(), nullptr);
    }

    if (!::WinHttpSendRequest(request.get(), WINHTTP_NO_ADDITIONAL_HEADERS, 0, nullptr, 0, 0,
                              0)) {
        DWORD e = ::GetLastError();
        setError(e, deadlineHit() ? L"请求超时" : L"发送请求失败");
        return finish();
    }
    if (deadlineHit()) {
        setError(ERROR_WINHTTP_TIMEOUT, L"请求超时");
        return finish();
    }
    if (!::WinHttpReceiveResponse(request.get(), nullptr)) {
        DWORD e = ::GetLastError();
        setError(e, deadlineHit() ? L"等待响应超时" : L"接收响应失败");
        return finish();
    }

    DWORD status = 0;
    DWORD statusLen = sizeof(status);
    if (!::WinHttpQueryHeaders(request.get(),
                               WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                               WINHTTP_HEADER_NAME_BY_INDEX, &status, &statusLen,
                               WINHTTP_NO_HEADER_INDEX)) {
        DWORD e = ::GetLastError();
        setError(e, L"无法读取 HTTP 状态码");
        return finish();
    }
    res.httpStatus = status;
    res.etag = QueryHeader(request.get(), L"ETag");
    res.lastModified = QueryHeader(request.get(), L"Last-Modified");
    res.contentType = QueryHeader(request.get(), L"Content-Type");

    if (status == HTTP_STATUS_NOT_MODIFIED) {
        // 304：只更新 last_check_ft，不解析、不通知（需求 7.2）
        res.ok = true;
        res.notModified = true;
        return finish();
    }
    if (status < 200 || status >= 300) {
        setError(0, Format(L"HTTP %lu", status));
        return finish();
    }

    std::vector<char> buf(64 * 1024);
    for (;;) {
        if (deadlineHit()) {
            setError(ERROR_WINHTTP_TIMEOUT,
                     Format(L"读取超时（已用 %llu ms，上限 %u ms）",
                            static_cast<unsigned long long>(::GetTickCount64() - start),
                            req.timeoutMs));
            return finish();
        }
        DWORD got = 0;
        if (!::WinHttpReadData(request.get(), buf.data(),
                               static_cast<DWORD>(buf.size()), &got)) {
            DWORD e = ::GetLastError();
            setError(e, L"读取响应失败");
            return finish();
        }
        if (got == 0) break;
        // 限额判断：先比较再累加，避免响应远超上限时 size 溢出/内存爆掉（需求 7.4 / 禁忌 8）
        if (got > req.maxBytes || res.body.size() > req.maxBytes - got) {
            setError(0, Format(L"响应超过上限（%u 字节），已中止", req.maxBytes));
            return finish();
        }
        res.body.append(buf.data(), got);
    }

    res.ok = true;
    return finish();
}

FetchRequest MakeFetchRequest(const FeedConfig& feed, const FeedStat* stat,
                              const GlobalConf& global) {
    FetchRequest req;
    req.url = feed.url;
    if (stat) {
        req.etag = stat->etag;
        req.lastModified = stat->last_modified;
    }
    req.timeoutMs = feed.EffectiveTimeoutMs();
    req.maxBytes = global.max_response_bytes ? global.max_response_bytes : 2097152;
    req.authType = feed.auth_type;
    req.authUser = feed.auth_user;
    req.authPass = feed.auth_pass;
    req.headers = feed.headers;
    return req;
}

std::wstring DescribeSystemProxy() {
    WINHTTP_CURRENT_USER_IE_PROXY_CONFIG cfg{};
    if (!::WinHttpGetIEProxyConfigForCurrentUser(&cfg)) {
        return Format(L"读取失败（WinHTTP %lu）", ::GetLastError());
    }
    std::wstring out;
    auto append = [&](const std::wstring& part) {
        if (!out.empty()) out.append(L"；");
        out.append(part);
    };
    if (cfg.lpszProxy) append(std::wstring(L"代理 ") + cfg.lpszProxy);
    if (cfg.lpszProxyBypass) append(std::wstring(L"绕过 ") + cfg.lpszProxyBypass);
    if (cfg.lpszAutoConfigUrl) append(std::wstring(L"PAC ") + cfg.lpszAutoConfigUrl);
    if (cfg.fAutoDetect) append(L"自动检测（WPAD）");
    if (out.empty()) out = L"直连（未配置系统代理）";
    if (cfg.lpszProxy) ::GlobalFree(cfg.lpszProxy);
    if (cfg.lpszProxyBypass) ::GlobalFree(cfg.lpszProxyBypass);
    if (cfg.lpszAutoConfigUrl) ::GlobalFree(cfg.lpszAutoConfigUrl);
    return out;
}

}  // namespace wmr
