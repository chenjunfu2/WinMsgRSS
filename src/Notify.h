// Notify.h —— AUMID 注册与 Toast 通知（需求 9）。
//
// 合并策略不在这里，而在 App 的通知阶段；这里只负责"把给定消息发出去"，
// 这样合并规则可以被单独验证（history 里的条目与 Toast 条数不必相等）。
#pragma once

#include <string>
#include <vector>

#include "Paths.h"
#include "Util.h"

namespace wmr {

struct NotifyMessage {
    std::wstring title;   // 第一行
    std::wstring body;    // 第二行
    std::wstring launch;  // 点击协议 URL；空 = 点击无动作（合并通知）
    u32 feedId = 0;       // Tag = f<id>；同源新通知替换旧通知
    bool suppressPopup = false;  // 进通知中心但不弹横幅（quiet_policy=suppress）
};

// 幂等：注册表项 + 开始菜单快捷方式（需求 9.1），失败不阻断运行者启动。
bool RegisterAumid(const Paths& paths, std::wstring& err);
// --uninstall 清理上述两项
bool UnregisterAumid(const Paths& paths, std::wstring& err);

// 发送一批 Toast；返回是否全部成功。expireSeconds 控制通知中心里的保留时间。
bool ShowToasts(const std::vector<NotifyMessage>& messages, u32 expireSeconds,
                std::wstring& err);

}  // namespace wmr
