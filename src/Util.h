// Util.h —— 基础工具：字符串、哈希、时间、路径、二进制缓冲。
//
// 约定：
//  - 全程序内部字符串统一用 std::wstring（UTF-16），只在 I/O 边界转 UTF-8/ANSI。
//  - 时间统一用 Unix epoch 秒（UTC）在内存里流转，落盘用 FILETIME（UTC）。
//    绝不把本地时区运算散到各处：本地时间只在"格式化给人看"和"定点 HH:MM"时出现。
//  - 显示宽度单独实现（全角 = 2），否则中文表格必然错位（需求 10.4 / 14.3）。
#pragma once

#include <windows.h>

#include <cstdint>
#include <cstdarg>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace wmr {

using u8 = uint8_t;
using u16 = uint16_t;
using u32 = uint32_t;
using u64 = uint64_t;
using i64 = int64_t;

// ---------------------------------------------------------------- 字符串

std::string WideToUtf8(std::wstring_view s);
std::wstring Utf8ToWide(std::string_view s);
std::wstring AnsiToWide(std::string_view s, UINT cp);
std::string WideToAnsi(std::wstring_view s, UINT cp);

std::wstring Trim(std::wstring_view s);
std::wstring ToLower(std::wstring_view s);
std::wstring ToUpper(std::wstring_view s);
bool IEquals(std::wstring_view a, std::wstring_view b);
bool StartsWith(std::wstring_view s, std::wstring_view prefix);
bool EndsWith(std::wstring_view s, std::wstring_view suffix);
bool Contains(std::wstring_view s, std::wstring_view needle);

std::vector<std::wstring> Split(std::wstring_view s, wchar_t sep);
std::vector<std::wstring> SplitAny(std::wstring_view s, std::wstring_view seps);
// 引号感知的命令行切分：去引号，连续空白只切一次。
std::vector<std::wstring> SplitCommandLine(std::wstring_view line);
std::wstring Join(const std::vector<std::wstring>& parts, std::wstring_view sep);
std::wstring ReplaceAll(std::wstring_view s, std::wstring_view from, std::wstring_view to);

std::wstring Format(const wchar_t* fmt, ...);
std::wstring FormatV(const wchar_t* fmt, va_list ap);

bool ToU64(std::wstring_view s, u64& out);
bool ToI64(std::wstring_view s, i64& out);
bool ToU32(std::wstring_view s, u32& out);
std::wstring ToHex(u64 v, int minWidth = 0);
std::wstring ToDecimal(u64 v);

// 重复 count 次的 8 空格缩进之类的小工具
std::wstring Spaces(size_t n);

// ---------------------------------------------------------------- 显示宽度

// 终端显示宽度：CJK/全角字符记 2 列，组合字符记 0 列，其余 1 列。
size_t DisplayWidth(std::wstring_view s);
// 用空格补齐到 width 列（超宽则原样返回）。
std::wstring PadRight(std::wstring_view s, size_t width);
// 按显示宽度截断，超出时末尾补 "…"（省略号本身算 1 列）。
std::wstring TruncateDisplay(std::wstring_view s, size_t width);

// ---------------------------------------------------------------- 哈希

u64 Fnv1a64(const void* data, size_t len);
inline u64 Fnv1a64W(std::wstring_view s) {
    return Fnv1a64(s.data(), s.size() * sizeof(wchar_t));
}
inline u64 Fnv1a64A(std::string_view s) { return Fnv1a64(s.data(), s.size()); }

u32 Crc32(const void* data, size_t len);

// ---------------------------------------------------------------- 时间

// 当前 UTC Unix 秒。
i64 NowUnix();
i64 FileTimeToUnix(u64 ft);
u64 UnixToFileTime(i64 unix);
u64 NowFileTime();
// 本地时间 "YYYY-MM-DD HH:MM" / "YYYY-MM-DD HH:MM:SS"
std::wstring FormatLocal(i64 unix, bool withSeconds = true);
std::wstring FormatLocalFileTime(u64 ft, bool withSeconds = true);
// 日志用 "YYYY-MM-DD HH:MM:SS.mmm"（毫秒来自当前本地时间的系统时钟）
std::wstring FormatLocalNowMs();
// 从启动算起的人类可读时长："3 分 12 秒" / "2 小时 5 分"
std::wstring FormatElapsed(i64 seconds);
// "HH:MM" <-> 分钟数
bool ParseHHMM(std::wstring_view s, int& hour, int& minute);
std::wstring MakeHHMM(int hour, int minute);

// ---------------------------------------------------------------- 路径

std::wstring ExePath();
std::wstring ExeDir();
std::wstring JoinPath(std::wstring_view dir, std::wstring_view name);
bool EnsureDir(const std::wstring& dir);
bool FileExists(const std::wstring& path);

bool ReadWholeFile(const std::wstring& path, std::vector<u8>& out, DWORD* err = nullptr);
// 覆盖写：SetFilePointer(0) → 写 → SetEndOfFile。不自动备份（备份策略在 Config/History）。
bool WriteWholeFile(HANDLE h, const void* data, size_t len, DWORD* err = nullptr);

// 当前用户 SID 的稳定哈希（十六进制小写，16 字符）。管道名/互斥名用（需求 13.5）。
std::wstring UserSidHash();

// ---------------------------------------------------------------- 二进制缓冲

// 小端序写入器。所有落盘结构都经它，避免到处手写指针运算。
struct ByteWriter {
    std::vector<u8> buf;

    void Raw(const void* data, size_t len) {
        const u8* p = static_cast<const u8*>(data);
        buf.insert(buf.end(), p, p + len);
    }
    void U8(u8 v) { buf.push_back(v); }
    void U16(u16 v) {
        buf.push_back(static_cast<u8>(v & 0xFF));
        buf.push_back(static_cast<u8>(v >> 8));
    }
    void U32(u32 v) {
        for (int i = 0; i < 4; ++i) buf.push_back(static_cast<u8>(v >> (8 * i)));
    }
    void U64(u64 v) {
        for (int i = 0; i < 8; ++i) buf.push_back(static_cast<u8>(v >> (8 * i)));
    }
    // u32 字节长度 + UTF-16LE 数据
    void Str(std::wstring_view s);
    void Fill(size_t n) { buf.insert(buf.end(), n, 0); }
    size_t size() const { return buf.size(); }
};

// 小端序读取器。任何越界/长度异常都置 !Ok()，调用方最后统一检查，
// 这样解析损坏文件时不会出现半途野指针。
class ByteReader {
public:
    ByteReader(const u8* data, size_t len) : data_(data), len_(len) {}

    u8 U8();
    u16 U16();
    u32 U32();
    u64 U64();
    std::wstring Str();                      // 有长度上限保护，异常返回空并置错
    bool Raw(void* dst, size_t n);
    bool Skip(size_t n);

    bool Ok() const { return ok_; }
    size_t Pos() const { return pos_; }
    size_t Remaining() const { return ok_ ? len_ - pos_ : 0; }

private:
    const u8* data_;
    size_t len_;
    size_t pos_ = 0;
    bool ok_ = true;
};

}  // namespace wmr
