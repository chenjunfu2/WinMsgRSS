#include "Parse.h"

#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Web.Syndication.h>

#include <algorithm>
#include <chrono>
#include <cstring>

namespace wmr {

namespace {

bool DecodeCp(const char* data, size_t len, UINT cp, bool strict, std::wstring& out) {
    if (len == 0) {
        out.clear();
        return true;
    }
    if (cp == 1200 || cp == 1201) {
        if (len % 2 != 0) return false;
    }
    DWORD flags = strict ? MB_ERR_INVALID_CHARS : 0;
    int need = ::MultiByteToWideChar(cp, flags, data, static_cast<int>(len), nullptr, 0);
    if (need <= 0) return false;
    out.assign(static_cast<size_t>(need), L'\0');
    int got = ::MultiByteToWideChar(cp, flags, data, static_cast<int>(len), out.data(), need);
    if (got <= 0) return false;
    out.resize(static_cast<size_t>(got));
    return true;
}

// XML 声明里的 charset → Windows codepage。找不到返回 0。
UINT CharsetToCodepage(std::string charset) {
    for (auto& c : charset)
        c = static_cast<char>(::tolower(static_cast<unsigned char>(c)));
    if (charset == "utf-8" || charset == "utf8") return CP_UTF8;
    if (charset == "utf-16" || charset == "utf-16le") return 1200;
    if (charset == "utf-16be") return 1201;
    if (charset == "iso-8859-1" || charset == "latin1" || charset == "iso8859-1")
        return 28591;
    if (charset == "windows-1252" || charset == "cp1252") return 1252;
    if (charset == "gbk" || charset == "gb2312" || charset == "gb18030" ||
        charset == "x-gbk" || charset == "cp936")
        return 936;
    if (charset == "big5" || charset == "big-5" || charset == "cp950") return 950;
    if (charset == "shift_jis" || charset == "sjis" || charset == "cp932") return 932;
    if (charset == "euc-kr" || charset == "ks_c_5601-1987") return 949;
    if (charset == "us-ascii" || charset == "ascii") return 20127;
    return 0;
}

// 在文件头 512 字节里找 <?xml ... encoding="xxx"?>
UINT FindXmlEncoding(const std::string& body) {
    size_t limit = std::min<size_t>(body.size(), 512);
    std::string head = body.substr(0, limit);
    size_t decl = head.find("<?xml");
    if (decl == std::string::npos) return 0;
    size_t enc = head.find("encoding", decl);
    if (enc == std::string::npos) return 0;
    size_t eq = head.find('=', enc);
    if (eq == std::string::npos) return 0;
    size_t i = eq + 1;
    while (i < head.size() && (head[i] == ' ' || head[i] == '\t')) ++i;
    if (i >= head.size() || (head[i] != '"' && head[i] != '\'')) return 0;
    char quote = head[i++];
    size_t end = head.find(quote, i);
    if (end == std::string::npos) return 0;
    return CharsetToCodepage(head.substr(i, end - i));
}

std::wstring HexDigitsToChar(std::wstring_view digits, bool hex) {
    u64 value = 0;
    int base = hex ? 16 : 10;
    for (wchar_t c : digits) {
        int d = 0;
        if (c >= L'0' && c <= L'9') d = c - L'0';
        else if (hex && c >= L'a' && c <= L'f') d = 10 + (c - L'a');
        else if (hex && c >= L'A' && c <= L'F') d = 10 + (c - L'A');
        else return {};
        value = value * base + static_cast<u64>(d);
        if (value > 0x10FFFF) return {};
    }
    if (value == 0 || value > 0x10FFFF) return {};
    wchar_t buf[2];
    if (value <= 0xFFFF) {
        buf[0] = static_cast<wchar_t>(value);
        buf[1] = 0;
    } else {
        char32_t cp = static_cast<char32_t>(value) - 0x10000;
        buf[0] = static_cast<wchar_t>(0xD800 + (cp >> 10));
        buf[1] = static_cast<wchar_t>(0xDC00 + (cp & 0x3FF));
        return std::wstring(buf, 2);
    }
    return std::wstring(buf, 1);
}

std::wstring DecodeEntities(std::wstring_view s) {
    std::wstring out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] != L'&') {
            out.push_back(s[i]);
            continue;
        }
        size_t semi = s.find(L';', i + 1);
        if (semi == std::wstring_view::npos || semi - i > 12) {
            out.push_back(s[i]);
            continue;
        }
        std::wstring_view ent = s.substr(i + 1, semi - i - 1);
        if (ent == L"amp") out.push_back(L'&');
        else if (ent == L"lt") out.push_back(L'<');
        else if (ent == L"gt") out.push_back(L'>');
        else if (ent == L"quot") out.push_back(L'"');
        else if (ent == L"apos") out.push_back(L'\'');
        else if (ent == L"nbsp") out.push_back(L' ');
        else if (ent.size() > 1 && ent[0] == L'#') {
            std::wstring decoded;
            if (ent[1] == L'x' || ent[1] == L'X') {
                decoded = HexDigitsToChar(ent.substr(2), true);
            } else {
                decoded = HexDigitsToChar(ent.substr(1), false);
            }
            if (!decoded.empty()) out.append(decoded);
            else out.append(ent);
        } else {
            out.append(ent);
        }
        i = semi;
    }
    return out;
}

}  // namespace

bool DecodeToWide(const std::string& body, std::wstring& out) {
    out.clear();
    if (body.empty()) return true;
    const unsigned char* p = reinterpret_cast<const unsigned char*>(body.data());
    size_t n = body.size();

    // 1) BOM
    if (n >= 3 && p[0] == 0xEF && p[1] == 0xBB && p[2] == 0xBF) {
        return DecodeCp(body.data() + 3, n - 3, CP_UTF8, true, out);
    }
    if (n >= 2 && p[0] == 0xFF && p[1] == 0xFE) {
        return DecodeCp(body.data() + 2, n - 2, 1200, false, out);
    }
    if (n >= 2 && p[0] == 0xFE && p[1] == 0xFF) {
        return DecodeCp(body.data() + 2, n - 2, 1201, false, out);
    }
    // 无 BOM 的 UTF-16：XML 声明里大量 0x00 是明显特征（有些源就爱这么发）
    if (n >= 4 && p[0] == '<' && p[1] == 0) {
        return DecodeCp(body.data(), n, 1200, false, out);
    }
    if (n >= 4 && p[0] == 0 && p[1] == '<') {
        return DecodeCp(body.data(), n, 1201, false, out);
    }

    // 2) XML 声明
    UINT cp = FindXmlEncoding(body);
    if (cp != 0) {
        if (cp == CP_UTF8) {
            if (DecodeCp(body.data(), n, CP_UTF8, true, out)) return true;
            // 声明写着 UTF-8 但内容不是：退回系统 ANSI（宁可解析成功也别直接放弃）
            return DecodeCp(body.data(), n, CP_ACP, false, out);
        }
        return DecodeCp(body.data(), n, cp, false, out);
    }

    // 3) 都没找到 → UTF-8 严格，失败再按系统 ANSI(GBK)（需求 8.1）
    if (DecodeCp(body.data(), n, CP_UTF8, true, out)) return true;
    return DecodeCp(body.data(), n, CP_ACP, false, out);
}

std::wstring StripHtml(std::wstring_view s) {
    std::wstring out;
    out.reserve(s.size());
    bool inTag = false;
    for (size_t i = 0; i < s.size(); ++i) {
        wchar_t c = s[i];
        if (inTag) {
            if (c == L'>') inTag = false;
            continue;
        }
        if (c == L'<') {
            // <br>/<p> 之类的块级标签换成空格，避免把两个词粘在一起
            std::wstring head = ToLower(std::wstring(
                s.substr(i, std::min<size_t>(s.size() - i, 4))));
            if (StartsWith(head, L"<br") || StartsWith(head, L"<p>") ||
                StartsWith(head, L"<p ") || StartsWith(head, L"</p")) {
                if (!out.empty() && out.back() != L' ') out.push_back(L' ');
            }
            inTag = true;
            continue;
        }
        out.push_back(c);
    }
    std::wstring decoded = DecodeEntities(out);
    // 折叠空白
    std::wstring collapsed;
    collapsed.reserve(decoded.size());
    bool lastSpace = true;
    for (wchar_t c : decoded) {
        if (c == L' ' || c == L'\t' || c == L'\r' || c == L'\n' || c == 0x3000) {
            if (!lastSpace) collapsed.push_back(L' ');
            lastSpace = true;
        } else {
            collapsed.push_back(c);
            lastSpace = false;
        }
    }
    return Trim(collapsed);
}

void EnsureWinrtApartment() {
    static thread_local bool initialized = false;
    if (initialized) return;
    initialized = true;
    try {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
    } catch (...) {
        // 线程已经是别的 apartment（比如被启动器初始化过）：WinRT 仍可用，忽略。
    }
}

ParsedFeed ParseFeed(const std::string& body, u32 maxItems) {
    ParsedFeed out;
    EnsureWinrtApartment();

    std::wstring text;
    if (!DecodeToWide(body, text)) {
        out.error = L"无法确定文本编码";
        return out;
    }

    try {
        using winrt::Windows::Web::Syndication::SyndicationFeed;
        // 注意：Load 是实例方法，不是静态工厂（handoff §4.1）
        SyndicationFeed feed;
        feed.Load(text);

        if (auto title = feed.Title()) out.feedTitle = std::wstring(title.Text().c_str());

        auto items = feed.Items();
        u32 count = items.Size();
        u32 take = std::min(count, maxItems);
        out.items.reserve(take);
        i64 now = NowUnix();
        for (u32 i = 0; i < take; ++i) {
            auto item = items.GetAt(i);
            ParsedItem pi;

            if (auto title = item.Title()) pi.title = std::wstring(title.Text().c_str());
            if (pi.title.empty()) pi.title = L"(无标题)";
            if (pi.title.size() > 4096) pi.title.resize(4096);

            std::wstring id = std::wstring(item.Id().c_str());
            std::wstring uriText;
            if (auto uri = item.ItemUri()) {
                try {
                    uriText = std::wstring(uri.AbsoluteUri().c_str());
                } catch (...) {
                    uriText.clear();
                }
            }

            // 链接：ItemUri 在真实源上实测恒为空，必须从 Links() 兜底（handoff §4.4）
            std::wstring link = uriText;
            if (link.empty()) {
                auto links = item.Links();
                if (links) {
                    std::wstring fallback;
                    for (u32 li = 0; li < links.Size(); ++li) {
                        auto l = links.GetAt(li);
                        if (auto u = l.Uri()) {
                            std::wstring us;
                            try {
                                us = std::wstring(u.AbsoluteUri().c_str());
                            } catch (...) {
                                continue;
                            }
                            if (us.empty()) continue;
                            if (fallback.empty()) fallback = us;
                            std::wstring rel = std::wstring(l.Relationship().c_str());
                            if (rel.empty() || IEquals(rel, L"alternate")) {
                                fallback = us;
                                break;
                            }
                        }
                    }
                    link = fallback;
                }
            }
            if (link.size() > 4096) link.resize(4096);
            pi.link = link;

            // 时间统一转 UTC epoch；不做本地时区运算（历史 Python 版在此处有 -8h bug）
            i64 published = 0;
            auto pd = item.PublishedDate();
            if (pd.time_since_epoch().count() != 0) {
                published = std::chrono::duration_cast<std::chrono::seconds>(
                                winrt::clock::to_sys(pd).time_since_epoch())
                                .count();
            }
            if (published == 0) {
                auto lu = item.LastUpdatedTime();
                if (lu.time_since_epoch().count() != 0) {
                    published = std::chrono::duration_cast<std::chrono::seconds>(
                                    winrt::clock::to_sys(lu).time_since_epoch())
                                    .count();
                }
            }
            pi.published = published > 0 ? published : now;

            // guid：Id → ItemUri → FNV(title+published)（需求 8.2）。
            // 兜底哈希必须用"发布时间的确定值"而不是 now，否则同一条目每轮都会得到
            // 新哈希，去重彻底失效（宁可重复不丢，但也不能永远重复）。
            if (!id.empty()) {
                pi.guid = id;
            } else if (!uriText.empty()) {
                pi.guid = uriText;
            } else {
                pi.guid = ToHex(Fnv1a64W(pi.title + ToDecimal(static_cast<u64>(pi.published))),
                                16);
            }
            if (pi.guid.size() > 4096) pi.guid.resize(4096);

            if (auto summary = item.Summary()) pi.summary = StripHtml(summary.Text());
            if (pi.summary.size() > 300) {
                pi.summary.resize(299);
                pi.summary.push_back(L'…');
            }
            out.items.push_back(std::move(pi));
        }
        out.ok = true;
        return out;
    } catch (const winrt::hresult_error& e) {
        out.error = Format(L"解析失败：0x%08X %ls", static_cast<unsigned int>(e.code()),
                           e.message().c_str());
    } catch (const std::exception& e) {
        out.error = Format(L"解析异常：%hs", e.what());
    } catch (...) {
        out.error = L"解析异常（未知）";
    }
    // 需求 13.2：非 feed 内容记失败，日志里带前 200 字节便于排查
    if (out.error.size() < 500) {
        std::string head = body.substr(0, std::min<size_t>(body.size(), 200));
        for (auto& c : head)
            if (c == '\r' || c == '\n') c = ' ';
        out.error.append(L" | 响应开头：");
        out.error.append(Utf8ToWide(head));
    }
    return out;
}

}  // namespace wmr
