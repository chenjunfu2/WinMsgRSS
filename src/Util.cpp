#include "Util.h"

#include <sddl.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <mutex>

#pragma comment(lib, "advapi32.lib")  // ConvertSidToStringSidW
#pragma comment(lib, "shlwapi.lib")

namespace wmr {

// ================================================================ 字符串

std::string WideToUtf8(std::wstring_view s) {
    if (s.empty()) return {};
    int need = ::WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()),
                                     nullptr, 0, nullptr, nullptr);
    if (need <= 0) return {};
    std::string out(static_cast<size_t>(need), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()),
                          out.data(), need, nullptr, nullptr);
    return out;
}

std::wstring Utf8ToWide(std::string_view s) {
    if (s.empty()) return {};
    int need = ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()),
                                     nullptr, 0);
    if (need <= 0) return {};
    std::wstring out(static_cast<size_t>(need), L'\0');
    ::MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()),
                          out.data(), need);
    return out;
}

std::wstring AnsiToWide(std::string_view s, UINT cp) {
    if (s.empty()) return {};
    int need = ::MultiByteToWideChar(cp, 0, s.data(), static_cast<int>(s.size()),
                                     nullptr, 0);
    if (need <= 0) return {};
    std::wstring out(static_cast<size_t>(need), L'\0');
    ::MultiByteToWideChar(cp, 0, s.data(), static_cast<int>(s.size()), out.data(), need);
    return out;
}

std::string WideToAnsi(std::wstring_view s, UINT cp) {
    if (s.empty()) return {};
    int need = ::WideCharToMultiByte(cp, 0, s.data(), static_cast<int>(s.size()),
                                     nullptr, 0, nullptr, nullptr);
    if (need <= 0) return {};
    std::string out(static_cast<size_t>(need), '\0');
    ::WideCharToMultiByte(cp, 0, s.data(), static_cast<int>(s.size()), out.data(), need,
                          nullptr, nullptr);
    return out;
}

static bool IsSpace(wchar_t c) {
    return c == L' ' || c == L'\t' || c == L'\r' || c == L'\n' || c == L'\v' || c == L'\f';
}

std::wstring Trim(std::wstring_view s) {
    size_t b = 0;
    size_t e = s.size();
    while (b < e && IsSpace(s[b])) ++b;
    while (e > b && IsSpace(s[e - 1])) --e;
    return std::wstring(s.substr(b, e - b));
}

std::wstring ToLower(std::wstring_view s) {
    std::wstring out(s);
    if (!out.empty()) ::CharLowerBuffW(out.data(), static_cast<DWORD>(out.size()));
    return out;
}

std::wstring ToUpper(std::wstring_view s) {
    std::wstring out(s);
    if (!out.empty()) ::CharUpperBuffW(out.data(), static_cast<DWORD>(out.size()));
    return out;
}

bool IEquals(std::wstring_view a, std::wstring_view b) {
    if (a.size() != b.size()) return false;
    if (a.empty()) return true;
    return ::CompareStringOrdinal(a.data(), static_cast<int>(a.size()), b.data(),
                                  static_cast<int>(b.size()), TRUE) == CSTR_EQUAL;
}

bool StartsWith(std::wstring_view s, std::wstring_view prefix) {
    return s.size() >= prefix.size() && s.compare(0, prefix.size(), prefix) == 0;
}

bool EndsWith(std::wstring_view s, std::wstring_view suffix) {
    return s.size() >= suffix.size() &&
           s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool Contains(std::wstring_view s, std::wstring_view needle) {
    if (needle.empty()) return true;
    return s.find(needle) != std::wstring_view::npos;
}

std::vector<std::wstring> Split(std::wstring_view s, wchar_t sep) {
    std::vector<std::wstring> out;
    size_t start = 0;
    for (;;) {
        size_t pos = s.find(sep, start);
        if (pos == std::wstring_view::npos) {
            out.emplace_back(s.substr(start));
            break;
        }
        out.emplace_back(s.substr(start, pos - start));
        start = pos + 1;
    }
    return out;
}

std::vector<std::wstring> SplitAny(std::wstring_view s, std::wstring_view seps) {
    std::vector<std::wstring> out;
    std::wstring cur;
    for (wchar_t c : s) {
        if (seps.find(c) != std::wstring_view::npos) {
            if (!cur.empty()) out.push_back(cur);
            cur.clear();
        } else {
            cur.push_back(c);
        }
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

// 规则与 CommandLineToArgvW 的常见子集一致：空白分词、双引号包裹、
// 引号前的偶数个反斜杠是字面反斜杠，奇数个则转义引号。
// 只用于解析我们自己的命令行，不需要 %1 那种特殊展开。
std::vector<std::wstring> SplitCommandLine(std::wstring_view line) {
    std::vector<std::wstring> args;
    std::wstring cur;
    bool inQuote = false;
    bool hasToken = false;
    size_t i = 0;
    while (i < line.size()) {
        wchar_t c = line[i];
        if (c == L'"') {
            inQuote = !inQuote;
            hasToken = true;
            ++i;
            continue;
        }
        if (!inQuote && IsSpace(c)) {
            if (hasToken) {
                args.push_back(cur);
                cur.clear();
                hasToken = false;
            }
            ++i;
            continue;
        }
        if (c == L'\\') {
            size_t n = 0;
            while (i < line.size() && line[i] == L'\\') {
                ++n;
                ++i;
            }
            if (i < line.size() && line[i] == L'"') {
                cur.append(n / 2, L'\\');
                if (n % 2 == 0) {
                    // 反斜杠成对：它们只是字面反斜杠，引号交给下一轮当作定界符
                    --i;
                    continue;
                }
                cur.push_back(L'"');
                hasToken = true;
                ++i;
                continue;
            }
            cur.append(n, L'\\');
            hasToken = true;
            continue;
        }
        cur.push_back(c);
        hasToken = true;
        ++i;
    }
    if (hasToken) args.push_back(cur);
    return args;
}

std::wstring Join(const std::vector<std::wstring>& parts, std::wstring_view sep) {
    std::wstring out;
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i) out.append(sep);
        out.append(parts[i]);
    }
    return out;
}

std::wstring ReplaceAll(std::wstring_view s, std::wstring_view from,
                        std::wstring_view to) {
    if (from.empty()) return std::wstring(s);
    std::wstring out;
    out.reserve(s.size());
    size_t pos = 0;
    for (;;) {
        size_t hit = s.find(from, pos);
        if (hit == std::wstring_view::npos) {
            out.append(s.substr(pos));
            break;
        }
        out.append(s.substr(pos, hit - pos));
        out.append(to);
        pos = hit + from.size();
    }
    return out;
}

std::wstring FormatV(const wchar_t* fmt, va_list ap) {
    va_list ap2;
    va_copy(ap2, ap);
    int n = _vscwprintf(fmt, ap2);
    va_end(ap2);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    // data() 在 C++17 起可写，且保证 out[size()] 处有结尾 0。
    _vsnwprintf_s(out.data(), out.size() + 1, _TRUNCATE, fmt, ap);
    return out;
}

std::wstring Format(const wchar_t* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    std::wstring out = FormatV(fmt, ap);
    va_end(ap);
    return out;
}

bool ToU64(std::wstring_view s, u64& out) {
    std::wstring t = Trim(s);
    if (t.empty()) return false;
    wchar_t* end = nullptr;
    errno = 0;
    unsigned long long v = ::wcstoull(t.c_str(), &end, 10);
    if (errno != 0 || end == nullptr || *end != L'\0') return false;
    out = static_cast<u64>(v);
    return true;
}

bool ToI64(std::wstring_view s, i64& out) {
    std::wstring t = Trim(s);
    if (t.empty()) return false;
    wchar_t* end = nullptr;
    errno = 0;
    long long v = ::wcstoll(t.c_str(), &end, 10);
    if (errno != 0 || end == nullptr || *end != L'\0') return false;
    out = static_cast<i64>(v);
    return true;
}

bool ToU32(std::wstring_view s, u32& out) {
    u64 v = 0;
    if (!ToU64(s, v)) return false;
    if (v > 0xFFFFFFFFull) return false;
    out = static_cast<u32>(v);
    return true;
}

std::wstring ToHex(u64 v, int minWidth) {
    wchar_t buf[32];
    ::_snwprintf_s(buf, _countof(buf), _TRUNCATE, L"%llx",
                   static_cast<unsigned long long>(v));
    std::wstring s(buf);
    while (static_cast<int>(s.size()) < minWidth) s.insert(s.begin(), L'0');
    return s;
}

std::wstring ToDecimal(u64 v) {
    wchar_t buf[32];
    ::_snwprintf_s(buf, _countof(buf), _TRUNCATE, L"%llu",
                   static_cast<unsigned long long>(v));
    return buf;
}

std::wstring Spaces(size_t n) { return std::wstring(n, L' '); }

// ================================================================ 显示宽度

namespace {

// 返回下一个码点并推进 i；代理对合并成一个。
char32_t NextCodepoint(std::wstring_view s, size_t& i) {
    wchar_t c = s[i];
    if (c >= 0xD800 && c <= 0xDBFF && i + 1 < s.size()) {
        wchar_t lo = s[i + 1];
        if (lo >= 0xDC00 && lo <= 0xDFFF) {
            char32_t cp = 0x10000 + ((static_cast<char32_t>(c) - 0xD800) << 10) +
                          (static_cast<char32_t>(lo) - 0xDC00);
            i += 2;
            return cp;
        }
    }
    ++i;
    return static_cast<char32_t>(c);
}

bool IsZeroWidth(char32_t cp) {
    if (cp < 0x20) return true;                       // 控制字符
    if (cp >= 0x0300 && cp <= 0x036F) return true;    // 组合用附加符号
    if (cp == 0x200B || cp == 0x200C || cp == 0x200D) return true;
    if (cp == 0xFEFF) return true;                    // BOM
    return false;
}

// 东方宽字符（East Asian Wide/Fullwidth）的近似区间表。不需要做到 Unicode 全表，
// 覆盖中日韩、全角标点、常见 emoji 即可满足本项目的表格对齐。
bool IsWide(char32_t cp) {
    if (cp >= 0x1100 && cp <= 0x115F) return true;
    if (cp >= 0x2E80 && cp <= 0x303E) return true;
    if (cp >= 0x3041 && cp <= 0x33FF) return true;
    if (cp >= 0x3400 && cp <= 0x4DBF) return true;
    if (cp >= 0x4E00 && cp <= 0x9FFF) return true;
    if (cp >= 0xA000 && cp <= 0xA4CF) return true;
    if (cp >= 0xAC00 && cp <= 0xD7A3) return true;
    if (cp >= 0xF900 && cp <= 0xFAFF) return true;
    if (cp >= 0xFE10 && cp <= 0xFE19) return true;
    if (cp >= 0xFE30 && cp <= 0xFE6F) return true;
    if (cp >= 0xFF00 && cp <= 0xFF60) return true;
    if (cp >= 0xFFE0 && cp <= 0xFFE6) return true;
    if (cp >= 0x1F300 && cp <= 0x1F64F) return true;
    if (cp >= 0x1F900 && cp <= 0x1F9FF) return true;
    if (cp >= 0x20000 && cp <= 0x3FFFD) return true;
    return false;
}

size_t CodepointWidth(char32_t cp) {
    if (IsZeroWidth(cp)) return 0;
    return IsWide(cp) ? 2 : 1;
}

}  // namespace

size_t DisplayWidth(std::wstring_view s) {
    size_t w = 0;
    size_t i = 0;
    while (i < s.size()) w += CodepointWidth(NextCodepoint(s, i));
    return w;
}

std::wstring PadRight(std::wstring_view s, size_t width) {
    size_t w = DisplayWidth(s);
    if (w >= width) return std::wstring(s);
    std::wstring out(s);
    out.append(width - w, L' ');
    return out;
}

std::wstring TruncateDisplay(std::wstring_view s, size_t width) {
    if (DisplayWidth(s) <= width) return std::wstring(s);
    if (width == 0) return {};
    std::wstring out;
    size_t used = 0;
    size_t i = 0;
    while (i < s.size()) {
        size_t start = i;
        char32_t cp = NextCodepoint(s, i);
        size_t w = CodepointWidth(cp);
        if (used + w > width - 1) break;
        out.append(s.substr(start, i - start));
        used += w;
    }
    out.push_back(L'\u2026');
    return out;
}

// ================================================================ 哈希

u64 Fnv1a64(const void* data, size_t len) {
    const u8* p = static_cast<const u8*>(data);
    u64 h = 14695981039346656037ull;
    for (size_t i = 0; i < len; ++i) {
        h ^= p[i];
        h *= 1099511628211ull;
    }
    return h;
}

u32 Crc32(const void* data, size_t len) {
    static u32 table[256] = {};
    static std::once_flag once;
    std::call_once(once, [] {
        for (u32 i = 0; i < 256; ++i) {
            u32 c = i;
            for (int k = 0; k < 8; ++k)
                c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            table[i] = c;
        }
    });
    const u8* p = static_cast<const u8*>(data);
    u32 crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) crc = table[(crc ^ p[i]) & 0xFF] ^ (crc >> 8);
    return crc ^ 0xFFFFFFFFu;
}

// ================================================================ 时间

i64 NowUnix() {
    FILETIME ft;
    ::GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER v;
    v.LowPart = ft.dwLowDateTime;
    v.HighPart = ft.dwHighDateTime;
    return static_cast<i64>(v.QuadPart / 10000000ull) - 11644473600ll;
}

i64 FileTimeToUnix(u64 ft) {
    if (ft == 0) return 0;
    return static_cast<i64>(ft / 10000000ull) - 11644473600ll;
}

u64 UnixToFileTime(i64 unix) {
    if (unix <= 0) return 0;
    return (static_cast<u64>(unix) + 11644473600ull) * 10000000ull;
}

u64 NowFileTime() { return UnixToFileTime(NowUnix()); }

std::wstring FormatLocal(i64 unix, bool withSeconds) {
    if (unix <= 0) return L"—";
    time_t t = static_cast<time_t>(unix);
    struct tm tmv;
    if (::localtime_s(&tmv, &t) != 0) return L"—";
    if (withSeconds)
        return Format(L"%04d-%02d-%02d %02d:%02d:%02d", tmv.tm_year + 1900,
                      tmv.tm_mon + 1, tmv.tm_mday, tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
    return Format(L"%04d-%02d-%02d %02d:%02d", tmv.tm_year + 1900, tmv.tm_mon + 1,
                  tmv.tm_mday, tmv.tm_hour, tmv.tm_min);
}

std::wstring FormatLocalFileTime(u64 ft, bool withSeconds) {
    if (ft == 0) return L"—";
    return FormatLocal(FileTimeToUnix(ft), withSeconds);
}

std::wstring FormatLocalNowMs() {
    SYSTEMTIME st;
    ::GetLocalTime(&st);
    return Format(L"%04d-%02d-%02d %02d:%02d:%02d.%03d", st.wYear, st.wMonth, st.wDay,
                  st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
}

std::wstring FormatElapsed(i64 seconds) {
    if (seconds < 0) seconds = 0;
    if (seconds < 60) return Format(L"%lld 秒", static_cast<long long>(seconds));
    if (seconds < 3600) {
        return Format(L"%lld 分 %lld 秒", static_cast<long long>(seconds / 60),
                      static_cast<long long>(seconds % 60));
    }
    if (seconds < 86400) {
        return Format(L"%lld 小时 %lld 分", static_cast<long long>(seconds / 3600),
                      static_cast<long long>((seconds % 3600) / 60));
    }
    return Format(L"%lld 天 %lld 小时", static_cast<long long>(seconds / 86400),
                  static_cast<long long>((seconds % 86400) / 3600));
}

bool ParseHHMM(std::wstring_view s, int& hour, int& minute) {
    std::wstring t = Trim(s);
    size_t colon = t.find(L':');
    if (colon == std::wstring::npos) return false;
    u64 h = 0;
    u64 m = 0;
    if (!ToU64(t.substr(0, colon), h) || !ToU64(t.substr(colon + 1), m)) return false;
    if (t.size() - colon - 1 != 2) return false;  // 必须两位分钟，避免 "8:5" 歧义
    if (h > 23 || m > 59) return false;
    hour = static_cast<int>(h);
    minute = static_cast<int>(m);
    return true;
}

std::wstring MakeHHMM(int hour, int minute) {
    return Format(L"%02d:%02d", hour, minute);
}

// ================================================================ 路径

std::wstring ExePath() {
    // 需求 4.1：配置文件必须跟随 exe 目录，所以只能用 GetModuleFileNameW，
    // 绝不能用 GetCurrentDirectory（工作目录会被启动方式改变）。
    std::wstring buf(MAX_PATH, L'\0');
    for (;;) {
        DWORD n = ::GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (n == 0) return {};
        if (n < buf.size()) {
            buf.resize(n);
            return buf;
        }
        buf.resize(buf.size() * 2);
    }
}

std::wstring ExeDir() {
    std::wstring p = ExePath();
    size_t pos = p.find_last_of(L"\\/");
    if (pos == std::wstring::npos) return p;
    return p.substr(0, pos);
}

std::wstring JoinPath(std::wstring_view dir, std::wstring_view name) {
    std::wstring out(dir);
    if (!out.empty() && out.back() != L'\\' && out.back() != L'/') out.push_back(L'\\');
    out.append(name);
    return out;
}

bool EnsureDir(const std::wstring& dir) {
    if (dir.empty()) return false;
    DWORD attr = ::GetFileAttributesW(dir.c_str());
    if (attr != INVALID_FILE_ATTRIBUTES) return (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
    // 逐级创建，兼容 exe 目录下多级子目录。
    size_t pos = 0;
    std::wstring cur;
    if (dir.size() >= 2 && dir[1] == L':') {
        cur = dir.substr(0, 2);
        pos = 2;
    }
    while (pos <= dir.size()) {
        size_t sep = dir.find_first_of(L"\\/", pos);
        if (sep == std::wstring::npos) sep = dir.size();
        if (sep > pos) {
            std::wstring part = dir.substr(pos, sep - pos);
            if (!cur.empty() && cur.back() != L'\\') cur.push_back(L'\\');
            cur.append(part);
            if (!::CreateDirectoryW(cur.c_str(), nullptr) &&
                ::GetLastError() != ERROR_ALREADY_EXISTS) {
                return false;
            }
        }
        if (sep == dir.size()) break;
        pos = sep + 1;
    }
    return true;
}

bool FileExists(const std::wstring& path) {
    DWORD attr = ::GetFileAttributesW(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY);
}

bool ReadWholeFile(const std::wstring& path, std::vector<u8>& out, DWORD* err) {
    if (err) *err = 0;
    // 注意：这里要能读"别人正以独占方式打开"之外的普通文件；.bak 由同一进程写。
    HANDLE h = ::CreateFileW(path.c_str(), GENERIC_READ,
                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                             nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        if (err) *err = ::GetLastError();
        return false;
    }
    LARGE_INTEGER size{};
    if (!::GetFileSizeEx(h, &size) || size.QuadPart < 0 || size.QuadPart > 64 * 1024 * 1024) {
        if (err) *err = ERROR_FILE_INVALID;
        ::CloseHandle(h);
        return false;
    }
    out.resize(static_cast<size_t>(size.QuadPart));
    size_t done = 0;
    while (done < out.size()) {
        DWORD chunk = static_cast<DWORD>(std::min<size_t>(out.size() - done, 1u << 20));
        DWORD got = 0;
        if (!::ReadFile(h, out.data() + done, chunk, &got, nullptr) || got == 0) {
            if (err) *err = ::GetLastError();
            ::CloseHandle(h);
            return false;
        }
        done += got;
    }
    ::CloseHandle(h);
    return true;
}

bool WriteWholeFile(HANDLE h, const void* data, size_t len, DWORD* err) {
    if (err) *err = 0;
    LARGE_INTEGER zero{};
    if (!::SetFilePointerEx(h, zero, nullptr, FILE_BEGIN)) {
        if (err) *err = ::GetLastError();
        return false;
    }
    const u8* p = static_cast<const u8*>(data);
    size_t done = 0;
    while (done < len) {
        DWORD chunk = static_cast<DWORD>(std::min<size_t>(len - done, 1u << 20));
        DWORD wrote = 0;
        if (!::WriteFile(h, p + done, chunk, &wrote, nullptr) || wrote == 0) {
            if (err) *err = ::GetLastError();
            return false;
        }
        done += wrote;
    }
    if (!::SetEndOfFile(h)) {
        if (err) *err = ::GetLastError();
        return false;
    }
    ::FlushFileBuffers(h);
    return true;
}

std::wstring UserSidHash() {
    HANDLE token = nullptr;
    PSID sid = nullptr;
    if (!::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token)) return L"unknown";
    DWORD need = 0;
    ::GetTokenInformation(token, TokenUser, nullptr, 0, &need);
    std::vector<u8> buf(need ? need : 1);
    std::wstring result = L"unknown";
    if (need && ::GetTokenInformation(token, TokenUser, buf.data(), need, &need)) {
        sid = reinterpret_cast<TOKEN_USER*>(buf.data())->User.Sid;
        LPWSTR str = nullptr;
        if (::ConvertSidToStringSidW(sid, &str)) {
            result = ToHex(Fnv1a64W(str), 16);
            ::LocalFree(str);
        }
    }
    ::CloseHandle(token);
    return result;
}

// ================================================================ 二进制缓冲

void ByteWriter::Str(std::wstring_view s) {
    U32(static_cast<u32>(s.size() * sizeof(wchar_t)));
    if (!s.empty()) Raw(s.data(), s.size() * sizeof(wchar_t));
}

u8 ByteReader::U8() {
    if (!ok_ || pos_ + 1 > len_) {
        ok_ = false;
        return 0;
    }
    return data_[pos_++];
}

u16 ByteReader::U16() {
    if (!ok_ || pos_ + 2 > len_) {
        ok_ = false;
        return 0;
    }
    u16 v = static_cast<u16>(data_[pos_] | (data_[pos_ + 1] << 8));
    pos_ += 2;
    return v;
}

u32 ByteReader::U32() {
    if (!ok_ || pos_ + 4 > len_) {
        ok_ = false;
        return 0;
    }
    u32 v = 0;
    for (int i = 0; i < 4; ++i) v |= static_cast<u32>(data_[pos_ + i]) << (8 * i);
    pos_ += 4;
    return v;
}

u64 ByteReader::U64() {
    if (!ok_ || pos_ + 8 > len_) {
        ok_ = false;
        return 0;
    }
    u64 v = 0;
    for (int i = 0; i < 8; ++i) v |= static_cast<u64>(data_[pos_ + i]) << (8 * i);
    pos_ += 8;
    return v;
}

std::wstring ByteReader::Str() {
    u32 bytes = U32();
    if (!ok_) return {};
    // 保护：单字段上限 64 MB，且必须是偶数（UTF-16 码元数）；见需求 13.3 单字段 4096，
    // 但这里给配置项留出更大余量，真正的截断在写入侧做。
    if (bytes > 64u * 1024 * 1024 || (bytes % 2) != 0) {
        ok_ = false;
        return {};
    }
    if (pos_ + bytes > len_) {
        ok_ = false;
        return {};
    }
    std::wstring out(bytes / sizeof(wchar_t), L'\0');
    if (bytes) ::memcpy(out.data(), data_ + pos_, bytes);
    pos_ += bytes;
    return out;
}

bool ByteReader::Raw(void* dst, size_t n) {
    if (!ok_ || pos_ + n > len_) {
        ok_ = false;
        return false;
    }
    if (n) ::memcpy(dst, data_ + pos_, n);
    pos_ += n;
    return true;
}

bool ByteReader::Skip(size_t n) {
    if (!ok_ || pos_ + n > len_) {
        ok_ = false;
        return false;
    }
    pos_ += n;
    return true;
}

}  // namespace wmr
