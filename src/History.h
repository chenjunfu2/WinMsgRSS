// History.h —— history.dat（需求 4.3 / 9.5）。
//
// 一个"通知批次"= 一次调度唤醒产生的全部新条目（无论最终合并成几条 Toast），
// 是历史记录的单位；被合并掉、被 max_new_per_poll 截断的条目也全在这里，
// 保证 history 能查回"没看到的那几条"。
#pragma once

#include <windows.h>

#include <string>
#include <vector>

#include "Config.h"
#include "Paths.h"
#include "Util.h"

namespace wmr {

struct HistoryItem {
    u32 feed_id = 0;
    std::wstring feed_name;  // 冗余存：源被删后历史仍可读（需求 10.2 remove）
    std::wstring title;
    std::wstring link;
    std::wstring guid;
};

struct HistoryBatch {
    u64 batch_id = 0;
    u64 time_ft = 0;  // FILETIME，UTC
    u32 toast_count = 0;
    std::vector<HistoryItem> items;
};

class HistoryStore {
public:
    HistoryStore() = default;
    ~HistoryStore();
    HistoryStore(const HistoryStore&) = delete;
    HistoryStore& operator=(const HistoryStore&) = delete;

    // 独占打开；不存在则创建空库。损坏时回退 .bak，重建时原文件保留为 .corrupt-*。
    OpenStatus Open(std::wstring& err);
    void Close();
    // 管道线程仍可能在使用数据时调用：放弃句柄但不关闭（进程退出由系统回收）
    void Abandon() { h_ = INVALID_HANDLE_VALUE; }
    bool IsOpen() const { return h_ != INVALID_HANDLE_VALUE; }
    bool Save(std::wstring& err);

    // 追加一个批次并返回其 batch_id（不自动 Save，由调用方在批次结束时统一落盘）。
    u64 AppendBatch(u64 timeFt, u32 toastCount, std::vector<HistoryItem> items);

    // 保留策略：min(200 批, 7 天)，从最旧开始丢（需求 4.3）。
    void Trim();

    // 未读指针相关
    bool IsUnread(u64 batchId) const { return batchId >= unread_batch_id; }
    void MarkAllRead() { unread_batch_id = next_batch_id; }

    std::vector<u8> Serialize() const;

    u64 next_batch_id = 1;
    u64 unread_batch_id = 0;  // 该 id 及之后为未读
    std::vector<HistoryBatch> batches;  // 时间升序

private:
    bool Parse(const std::vector<u8>& data, std::wstring& err);
    bool WriteBytes(const std::vector<u8>& data, std::wstring& err);
    bool CopyCurrentToBak();
    bool ReadAll(std::vector<u8>& out) const;
    void ClampUnread();

    HANDLE h_ = INVALID_HANDLE_VALUE;
};

}  // namespace wmr
