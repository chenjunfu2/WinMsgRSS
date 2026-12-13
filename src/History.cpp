#include "History.h"

#include <algorithm>
#include <cstring>

namespace wmr {

namespace {

// 与 config.dat 完全一致的容器格式（需求 4.3：独立文件复用同一 Header + 单个 HIST 段）
constexpr u32 kMagic = 0x53524D57;  // 'WMRS'
constexpr u16 kVersion = 1;
constexpr u32 kSectionHist = 3;
constexpr size_t kHeaderSize = 24;
constexpr size_t kSectionHeaderSize = 12;
constexpr u32 kMaxBatches = 200;
constexpr i64 kMaxAgeSeconds = 7 * 86400;
constexpr u32 kMaxItemsPerBatch = 100000;

void PatchU32(std::vector<u8>& buf, size_t offset, u32 v) {
    for (int i = 0; i < 4; ++i) buf[offset + i] = static_cast<u8>(v >> (8 * i));
}

}  // namespace

HistoryStore::~HistoryStore() { Close(); }

void HistoryStore::Close() {
    if (h_ != INVALID_HANDLE_VALUE) {
        ::CloseHandle(h_);
        h_ = INVALID_HANDLE_VALUE;
    }
}

bool HistoryStore::ReadAll(std::vector<u8>& out) const {
    if (h_ == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    if (!::GetFileSizeEx(h_, &size)) return false;
    if (size.QuadPart < 0 || size.QuadPart > 64 * 1024 * 1024) return false;
    out.resize(static_cast<size_t>(size.QuadPart));
    if (out.empty()) return true;
    LARGE_INTEGER zero{};
    if (!::SetFilePointerEx(h_, zero, nullptr, FILE_BEGIN)) return false;
    size_t done = 0;
    while (done < out.size()) {
        DWORD chunk = static_cast<DWORD>(std::min<size_t>(out.size() - done, 1u << 20));
        DWORD got = 0;
        if (!::ReadFile(h_, out.data() + done, chunk, &got, nullptr) || got == 0) return false;
        done += got;
    }
    return true;
}

bool HistoryStore::CopyCurrentToBak() {
    std::vector<u8> current;
    if (!ReadAll(current)) return false;
    if (current.empty()) return true;
    HANDLE bak = ::CreateFileW(Paths::Get().historyBak.c_str(), GENERIC_WRITE, 0, nullptr,
                               CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (bak == INVALID_HANDLE_VALUE) return false;
    bool ok = WriteWholeFile(bak, current.data(), current.size(), nullptr);
    ::CloseHandle(bak);
    return ok;
}

bool HistoryStore::WriteBytes(const std::vector<u8>& data, std::wstring& err) {
    DWORD werr = 0;
    if (!WriteWholeFile(h_, data.data(), data.size(), &werr)) {
        err = Format(L"写历史失败（错误 %lu）", werr);
        return false;
    }
    return true;
}

std::vector<u8> HistoryStore::Serialize() const {
    ByteWriter hist;
    hist.U64(next_batch_id);
    hist.U64(unread_batch_id);
    hist.U32(static_cast<u32>(batches.size()));
    for (const auto& b : batches) {
        hist.U64(b.batch_id);
        hist.U64(b.time_ft);
        hist.U32(b.toast_count);
        hist.U32(static_cast<u32>(b.items.size()));
        for (const auto& it : b.items) {
            hist.U32(it.feed_id);
            hist.Str(it.feed_name);
            hist.Str(it.title);
            hist.Str(it.link);
            hist.Str(it.guid);
        }
    }

    ByteWriter out;
    out.U32(kMagic);
    out.U16(kVersion);
    out.U16(0);
    out.U32(0);  // total_size，稍后回填
    out.U32(0);  // crc32，稍后回填
    out.U32(1);  // section_count
    out.U32(0);  // reserved
    out.U32(kSectionHist);
    out.U32(static_cast<u32>(hist.size()));
    out.U32(Crc32(hist.buf.data(), hist.size()));
    if (!hist.buf.empty()) out.Raw(hist.buf.data(), hist.buf.size());

    u32 total = static_cast<u32>(out.size());
    PatchU32(out.buf, 8, total);
    PatchU32(out.buf, 12, Crc32(out.buf.data() + kHeaderSize, total - kHeaderSize));
    return std::move(out.buf);
}

bool HistoryStore::Parse(const std::vector<u8>& data, std::wstring& err) {
    if (data.size() < kHeaderSize) {
        err = L"文件太短";
        return false;
    }
    ByteReader r(data.data(), data.size());
    u32 magic = r.U32();
    u16 version = r.U16();
    r.U16();
    u32 totalSize = r.U32();
    u32 crc = r.U32();
    u32 sectionCount = r.U32();
    r.U32();
    if (!r.Ok() || magic != kMagic) {
        err = L"文件头标识不正确";
        return false;
    }
    if (version > kVersion) {
        err = Format(L"历史由更新版本创建（v%u > v%u）", version, kVersion);
        return false;
    }
    if (totalSize != data.size()) {
        err = L"文件长度不一致";
        return false;
    }
    if (Crc32(data.data() + kHeaderSize, totalSize - kHeaderSize) != crc) {
        err = L"CRC 校验失败";
        return false;
    }
    if (sectionCount > 64) {
        err = L"段数量异常";
        return false;
    }

    size_t pos = kHeaderSize;
    bool gotHist = false;
    for (u32 i = 0; i < sectionCount; ++i) {
        if (pos + kSectionHeaderSize > data.size()) {
            err = L"段头越界";
            return false;
        }
        ByteReader sr(data.data() + pos, data.size() - pos);
        u32 type = sr.U32();
        u32 size = sr.U32();
        u32 scrc = sr.U32();
        if (pos + kSectionHeaderSize + size > data.size()) {
            err = L"段长度越界";
            return false;
        }
        const u8* payload = data.data() + pos + kSectionHeaderSize;
        if (Crc32(payload, size) != scrc) {
            err = L"段 CRC 校验失败";
            return false;
        }
        if (type == kSectionHist) {
            ByteReader hr(payload, size);
            next_batch_id = hr.U64();
            unread_batch_id = hr.U64();
            u32 count = hr.U32();
            if (!hr.Ok() || count > 100000) {
                err = L"批次数量异常";
                return false;
            }
            batches.clear();
            batches.reserve(count);
            for (u32 bi = 0; bi < count; ++bi) {
                HistoryBatch b;
                b.batch_id = hr.U64();
                b.time_ft = hr.U64();
                b.toast_count = hr.U32();
                u32 itemCount = hr.U32();
                if (!hr.Ok() || itemCount > kMaxItemsPerBatch) {
                    err = L"条目数量异常";
                    return false;
                }
                b.items.reserve(itemCount);
                for (u32 ii = 0; ii < itemCount; ++ii) {
                    HistoryItem it;
                    it.feed_id = hr.U32();
                    it.feed_name = hr.Str();
                    it.title = hr.Str();
                    it.link = hr.Str();
                    it.guid = hr.Str();
                    if (!hr.Ok()) {
                        err = L"条目解析失败";
                        return false;
                    }
                    b.items.push_back(std::move(it));
                }
                batches.push_back(std::move(b));
            }
            gotHist = true;
        }
        pos += kSectionHeaderSize + size;
    }
    if (!gotHist) {
        // 空库（只有 Header、无 HIST 段）也算合法
        batches.clear();
        next_batch_id = 1;
        unread_batch_id = 0;
    }
    if (next_batch_id == 0) next_batch_id = 1;
    ClampUnread();
    return true;
}

void HistoryStore::ClampUnread() {
    if (unread_batch_id > next_batch_id) unread_batch_id = next_batch_id;
    if (!batches.empty() && unread_batch_id < batches.front().batch_id)
        unread_batch_id = batches.front().batch_id;
}

OpenStatus HistoryStore::Open(std::wstring& err) {
    Close();
    err.clear();
    const Paths& p = Paths::Get();

    // 需求 3.4：运行者与客户端都用独占打开（共享模式 0），后来者直接失败。
    h_ = ::CreateFileW(p.history.c_str(), GENERIC_READ | GENERIC_WRITE, 0,
                       nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h_ == INVALID_HANDLE_VALUE) {
        DWORD e = ::GetLastError();
        if (e == ERROR_SHARING_VIOLATION || e == ERROR_LOCK_VIOLATION) {
            err = Format(L"历史文件正被另一个进程占用：%ls", p.history.c_str());
            return OpenStatus::SharingViolation;
        }
        err = Format(L"无法打开历史文件（错误 %lu）：%ls", e, p.history.c_str());
        return OpenStatus::IoError;
    }

    std::vector<u8> data;
    if (!ReadAll(data)) {
        err = Format(L"读取历史文件失败：%ls", p.history.c_str());
        Close();
        return OpenStatus::IoError;
    }
    next_batch_id = 1;
    unread_batch_id = 0;
    batches.clear();

    if (data.empty()) {
        if (!Save(err)) {
            Close();
            return OpenStatus::IoError;
        }
        return OpenStatus::Ok;
    }

    std::wstring parseErr;
    if (Parse(data, parseErr)) return OpenStatus::Ok;

    std::wstring corruptPath = p.CorruptName(p.history);
    HANDLE cp = ::CreateFileW(corruptPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (cp != INVALID_HANDLE_VALUE) {
        WriteWholeFile(cp, data.data(), data.size(), nullptr);
        ::CloseHandle(cp);
    }

    next_batch_id = 1;
    unread_batch_id = 0;
    batches.clear();

    std::vector<u8> bak;
    std::wstring bakParseErr;
    if (ReadWholeFile(p.historyBak, bak, nullptr) && !bak.empty()) {
        if (Parse(bak, bakParseErr)) {
            std::wstring werr;
            if (!WriteBytes(bak, werr)) {
                err = werr;
                Close();
                return OpenStatus::IoError;
            }
            err = Format(L"历史损坏（%ls），已从 history.bak 恢复；原文件保留为 %ls",
                         parseErr.c_str(), corruptPath.c_str());
            return OpenStatus::Ok;
        }
    }

    next_batch_id = 1;
    unread_batch_id = 0;
    batches.clear();
    if (!Save(err)) {
        Close();
        return OpenStatus::IoError;
    }
    err = Format(L"历史损坏且无法从备份恢复（%ls），已重建空历史；原文件保留为 %ls",
                 parseErr.c_str(), corruptPath.c_str());
    return OpenStatus::Ok;
}

bool HistoryStore::Save(std::wstring& err) {
    err.clear();
    if (h_ == INVALID_HANDLE_VALUE) {
        err = L"历史文件未打开";
        return false;
    }
    std::vector<u8> data = Serialize();
    std::wstring bakErr;
    if (!CopyCurrentToBak()) bakErr = L"写入 history.bak 失败（旧历史未能备份）";
    if (!WriteBytes(data, err)) return false;
    if (!bakErr.empty()) err = bakErr;
    return true;
}

u64 HistoryStore::AppendBatch(u64 timeFt, u32 toastCount, std::vector<HistoryItem> items) {
    HistoryBatch b;
    b.batch_id = next_batch_id++;
    b.time_ft = timeFt;
    b.toast_count = toastCount;
    b.items = std::move(items);
    batches.push_back(std::move(b));
    Trim();
    return batches.back().batch_id;
}

void HistoryStore::Trim() {
    i64 cutoff = NowUnix() - kMaxAgeSeconds;
    // 从最旧开始丢：既限制批次数，也限制时间跨度（需求 4.3）。
    while (batches.size() > kMaxBatches) batches.erase(batches.begin());
    while (!batches.empty() && FileTimeToUnix(batches.front().time_ft) < cutoff)
        batches.erase(batches.begin());
    ClampUnread();
}

}  // namespace wmr
