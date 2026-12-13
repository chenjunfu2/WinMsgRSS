// Parse.h —— 编码嗅探 + SyndicationFeed 映射（需求 8.1 / 8.2）。
//
// SyndicationFeed::Load 接收宽字符串，所以必须先转码；这层也负责把 WinRT 的
// 对象模型压成项目内部的 ParsedItem，避免 WinRT 类型泄漏到别处。
#pragma once

#include <string>
#include <vector>

#include "Util.h"

namespace wmr {

struct ParsedItem {
    std::wstring title;
    std::wstring guid;
    std::wstring link;
    std::wstring summary;
    i64 published = 0;  // UTC epoch 秒
};

struct ParsedFeed {
    bool ok = false;
    std::wstring feedTitle;
    std::vector<ParsedItem> items;
    std::wstring error;
};

// 编码嗅探：BOM → XML 声明 → UTF-8 严格 → 系统 ANSI（需求 8.1）
bool DecodeToWide(const std::string& body, std::wstring& out);

// 解析 feed，最多取 maxItems 条。失败时 ok=false 且 error 有原因（含前若干字节便于排查）。
ParsedFeed ParseFeed(const std::string& body, u32 maxItems);

// 条目去重键：FNV-1a 64 of guid（需求 8.3）。所有去重路径必须用同一个函数。
inline u64 ItemGuidHash(std::wstring_view guid) { return Fnv1a64W(guid); }

// 去 HTML 标签 + 解码常见实体 + 折叠空白
std::wstring StripHtml(std::wstring_view s);

// C++/WinRT 要求调用线程已初始化 apartment；工作线程、管道线程都要各自调一次。
// 已初始化时重复调用是安全的（失败被吞掉）。
void EnsureWinrtApartment();

}  // namespace wmr
