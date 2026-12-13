#include "Config.h"

#include <cstring>

namespace wmr {

namespace {

// 文件格式常量（需求 4.2）
constexpr u32 kMagic = 0x53524D57;  // 'WMRS'
constexpr u16 kVersion = 1;
constexpr u32 kSectionConf = 1;
constexpr u32 kSectionStat = 2;
constexpr u32 kSectionHist = 3;
constexpr size_t kHeaderSize = 24;
constexpr size_t kSectionHeaderSize = 12;
// 防畸形文件：这些上限只在解析时生效，正常数据远小于它。
constexpr u32 kMaxFeeds = 10000;
constexpr u32 kMaxDaily = 100;
constexpr u32 kMaxHeaders = 100;
constexpr u32 kMaxSeen = 100000;

void PatchU32(std::vector<u8>& buf, size_t offset, u32 v) {
    for (int i = 0; i < 4; ++i) buf[offset + i] = static_cast<u8>(v >> (8 * i));
}

void WriteHeader(ByteWriter& w, u32 totalSize, u32 crc, u32 sectionCount) {
    w.U32(kMagic);
    w.U16(kVersion);
    w.U16(0);  // flags：bit0 曾是"含 HIST 段"，保留不用
    w.U32(totalSize);
    w.U32(crc);
    w.U32(sectionCount);
    w.U32(0);  // reserved
}

void WriteSection(ByteWriter& out, u32 type, const std::vector<u8>& payload) {
    out.U32(type);
    out.U32(static_cast<u32>(payload.size()));
    out.U32(Crc32(payload.data(), payload.size()));
    if (!payload.empty()) out.Raw(payload.data(), payload.size());
}

void WriteGlobal(ByteWriter& w, const GlobalConf& g) {
    w.U32(g.global_interval_sec);
    w.U8(g.jitter_percent);
    w.U32(g.retry_backoff_max_sec);
    w.U32(g.max_response_bytes);
    w.U32(g.max_items_scan);
    w.U32(g.max_new_per_poll);
    w.U32(g.merge_per_feed_max);
    w.U32(g.merge_global_max);
    w.U32(g.slow_timeout_ms);
    w.U32(g.serial_max_sources);
    w.U32(g.parallel_workers);
    w.U8(g.proxy_mode);
    w.Str(g.proxy_url);
    w.Str(g.proxy_bypass);
    w.Str(g.user_agent);
    w.U8(g.quiet_policy);
    w.U8(g.first_run_seed);
    w.U8(g.catchup_on_start);
    w.U32(g.log_max_bytes);
    w.U8(g.log_max_files);
    w.U32(static_cast<u32>(g.daily_times.size()));
    for (const auto& t : g.daily_times) w.Str(t);

    // —— v1 段尾追加字段（需求 4.5：新增字段追加到段尾，旧版本读取时忽略）——
    w.U8(g.log_level);
    w.U8(g.show_summary);
    w.U32(g.notify_expire_sec);
    w.U32(g.seen_limit);
    w.U32(g.fail_warn_threshold);
}

void WriteFeed(ByteWriter& w, const FeedConfig& f) {
    w.U32(f.id);
    w.Str(f.name);
    w.Str(f.url);
    w.U8(f.enabled);
    w.U8(f.follow_global);
    w.U32(f.interval_sec);
    w.U32(static_cast<u32>(f.daily_times.size()));
    for (const auto& t : f.daily_times) w.Str(t);
    w.U32(f.timeout_ms);
    w.U32(f.max_items_scan);
    w.U32(f.max_new_per_poll);
    w.U32(f.max_age_days);
    w.Str(f.title_prefix);
    w.U8(f.silent);
    w.U8(f.quiet_policy);
    w.Str(f.keyword_include);
    w.Str(f.keyword_exclude);
    w.U8(f.auth_type);
    w.Str(f.auth_user);
    w.Str(f.auth_pass);
    w.U16(static_cast<u16>(f.headers.size()));
    for (const auto& h : f.headers) {
        w.Str(h.first);
        w.Str(h.second);
    }
}

bool ReadGlobal(ByteReader& r, GlobalConf& g) {
    g.global_interval_sec = r.U32();
    g.jitter_percent = r.U8();
    g.retry_backoff_max_sec = r.U32();
    g.max_response_bytes = r.U32();
    g.max_items_scan = r.U32();
    g.max_new_per_poll = r.U32();
    g.merge_per_feed_max = r.U32();
    g.merge_global_max = r.U32();
    g.slow_timeout_ms = r.U32();
    g.serial_max_sources = r.U32();
    g.parallel_workers = r.U32();
    g.proxy_mode = r.U8();
    g.proxy_url = r.Str();
    g.proxy_bypass = r.Str();
    g.user_agent = r.Str();
    g.quiet_policy = r.U8();
    g.first_run_seed = r.U8();
    g.catchup_on_start = r.U8();
    g.log_max_bytes = r.U32();
    g.log_max_files = r.U8();
    u32 dailyCount = r.U32();
    if (!r.Ok() || dailyCount > kMaxDaily) return false;
    g.daily_times.clear();
    for (u32 i = 0; i < dailyCount; ++i) {
        if (!r.Ok()) return false;
        g.daily_times.push_back(r.Str());
    }
    // 追加字段可能不存在（更早的 v1 写入），逐个按剩余字节判断。
    if (r.Ok() && r.Remaining() >= 1) g.log_level = r.U8();
    if (r.Ok() && r.Remaining() >= 1) g.show_summary = r.U8();
    if (r.Ok() && r.Remaining() >= 4) g.notify_expire_sec = r.U32();
    if (r.Ok() && r.Remaining() >= 4) g.seen_limit = r.U32();
    if (r.Ok() && r.Remaining() >= 4) g.fail_warn_threshold = r.U32();
    return r.Ok();
}

bool ReadFeed(ByteReader& r, FeedConfig& f) {
    f.id = r.U32();
    f.name = r.Str();
    f.url = r.Str();
    f.enabled = r.U8();
    f.follow_global = r.U8();
    f.interval_sec = r.U32();
    u32 dailyCount = r.U32();
    if (!r.Ok() || dailyCount > kMaxDaily) return false;
    f.daily_times.clear();
    for (u32 i = 0; i < dailyCount; ++i) {
        if (!r.Ok()) return false;
        f.daily_times.push_back(r.Str());
    }
    f.timeout_ms = r.U32();
    f.max_items_scan = r.U32();
    f.max_new_per_poll = r.U32();
    f.max_age_days = r.U32();
    f.title_prefix = r.Str();
    f.silent = r.U8();
    f.quiet_policy = r.U8();
    f.keyword_include = r.Str();
    f.keyword_exclude = r.Str();
    f.auth_type = r.U8();
    f.auth_user = r.Str();
    f.auth_pass = r.Str();
    u16 headerCount = r.U16();
    if (!r.Ok() || headerCount > kMaxHeaders) return false;
    f.headers.clear();
    for (u16 i = 0; i < headerCount; ++i) {
        if (!r.Ok()) return false;
        std::wstring k = r.Str();
        std::wstring v = r.Str();
        f.headers.emplace_back(std::move(k), std::move(v));
    }
    return r.Ok();
}

void WriteStat(ByteWriter& w, const FeedStat& s) {
    w.U32(s.feed_id);
    w.U64(s.last_check_ft);
    w.U64(s.last_success_ft);
    w.U32(s.fail_count);
    w.Str(s.etag);
    w.Str(s.last_modified);
    w.U32(static_cast<u32>(s.seen.size()));
    for (u64 h : s.seen) w.U64(h);
}

bool ReadStat(ByteReader& r, FeedStat& s) {
    s.feed_id = r.U32();
    s.last_check_ft = r.U64();
    s.last_success_ft = r.U64();
    s.fail_count = r.U32();
    s.etag = r.Str();
    s.last_modified = r.Str();
    u32 count = r.U32();
    if (!r.Ok() || count > kMaxSeen) return false;
    s.seen.clear();
    s.seen.reserve(count);
    for (u32 i = 0; i < count; ++i) {
        if (!r.Ok()) return false;
        s.seen.push_back(r.U64());
    }
    return r.Ok();
}

}  // namespace

const wchar_t* ProxyModeName(ProxyMode m) {
    switch (m) {
        case ProxyMode::Auto:
            return L"auto";
        case ProxyMode::Manual:
            return L"manual";
        case ProxyMode::Direct:
            return L"direct";
    }
    return L"auto";
}

const wchar_t* QuietPolicyName(QuietPolicy p) {
    switch (p) {
        case QuietPolicy::Suppress:
            return L"suppress";
        case QuietPolicy::Drop:
            return L"drop";
        case QuietPolicy::Always:
            return L"always";
    }
    return L"suppress";
}

bool ParseProxyMode(std::wstring_view s, ProxyMode& out) {
    std::wstring t = ToLower(Trim(s));
    if (t == L"auto") {
        out = ProxyMode::Auto;
        return true;
    }
    if (t == L"manual") {
        out = ProxyMode::Manual;
        return true;
    }
    if (t == L"direct" || t == L"none") {
        out = ProxyMode::Direct;
        return true;
    }
    return false;
}

bool ParseQuietPolicy(std::wstring_view s, QuietPolicy& out) {
    std::wstring t = ToLower(Trim(s));
    if (t == L"suppress") {
        out = QuietPolicy::Suppress;
        return true;
    }
    if (t == L"drop") {
        out = QuietPolicy::Drop;
        return true;
    }
    if (t == L"always") {
        out = QuietPolicy::Always;
        return true;
    }
    return false;
}

const wchar_t* OpenStatusText(OpenStatus s) {
    switch (s) {
        case OpenStatus::Ok:
            return L"成功";
        case OpenStatus::SharingViolation:
            return L"被占用";
        case OpenStatus::VersionTooNew:
            return L"由更新版本创建";
        case OpenStatus::CorruptUnrecoverable:
            return L"损坏且无法恢复";
        case OpenStatus::IoError:
            return L"I/O 错误";
    }
    return L"未知错误";
}

// ================================================================ FeedStat

bool FeedStat::SeenContains(u64 h) const {
    for (u64 v : seen)
        if (v == h) return true;
    return false;
}

void FeedStat::AddSeen(u64 h, u32 limit) {
    if (limit < 1) limit = 1;
    seen.push_back(h);
    if (seen.size() > limit) seen.erase(seen.begin(), seen.begin() + (seen.size() - limit));
}

// ================================================================ ConfigStore

ConfigStore::~ConfigStore() { Close(); }

void ConfigStore::Close() {
    if (h_ != INVALID_HANDLE_VALUE) {
        ::CloseHandle(h_);
        h_ = INVALID_HANDLE_VALUE;
    }
    fileSize_ = 0;
}

bool ConfigStore::ReadAll(std::vector<u8>& out) const {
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

bool ConfigStore::CopyCurrentToBak() {
    std::vector<u8> current;
    if (!ReadAll(current)) return false;
    if (current.empty()) return true;  // 新文件没有可备份的内容
    HANDLE bak = ::CreateFileW(Paths::Get().configBak.c_str(), GENERIC_WRITE, 0, nullptr,
                               CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (bak == INVALID_HANDLE_VALUE) return false;
    DWORD err = 0;
    bool ok = WriteWholeFile(bak, current.data(), current.size(), &err);
    ::CloseHandle(bak);
    return ok;
}

bool ConfigStore::WriteBytes(const std::vector<u8>& data, std::wstring& err) {
    DWORD werr = 0;
    if (!WriteWholeFile(h_, data.data(), data.size(), &werr)) {
        err = Format(L"写配置失败（错误 %lu）", werr);
        return false;
    }
    fileSize_ = static_cast<u32>(data.size());
    return true;
}

std::vector<u8> ConfigStore::Serialize() const {
    ByteWriter conf;
    WriteGlobal(conf, global);
    conf.U32(static_cast<u32>(feeds.size()));
    for (const auto& f : feeds) WriteFeed(conf, f);
    // 段尾再追加 next_feed_id（自增 ID 不复用，必须持久化）
    conf.U32(next_feed_id);

    ByteWriter stat;
    stat.U32(static_cast<u32>(stats.size()));
    for (const auto& s : stats) WriteStat(stat, s);

    ByteWriter out;
    WriteHeader(out, 0, 0, 2);
    WriteSection(out, kSectionConf, conf.buf);
    WriteSection(out, kSectionStat, stat.buf);

    u32 total = static_cast<u32>(out.size());
    u32 crc = Crc32(out.buf.data() + kHeaderSize, total - kHeaderSize);
    PatchU32(out.buf, 8, total);
    PatchU32(out.buf, 12, crc);
    return std::move(out.buf);
}

bool ConfigStore::Parse(const std::vector<u8>& data, std::wstring& err,
                        bool& versionTooNew) {
    versionTooNew = false;
    if (data.size() < kHeaderSize) {
        err = L"文件太短";
        return false;
    }
    ByteReader r(data.data(), data.size());
    u32 magic = r.U32();
    u16 version = r.U16();
    r.U16();  // flags
    u32 totalSize = r.U32();
    u32 crc = r.U32();
    u32 sectionCount = r.U32();
    r.U32();  // reserved
    if (!r.Ok() || magic != kMagic) {
        err = L"文件头标识不正确";
        return false;
    }
    if (version > kVersion) {
        versionTooNew = true;
        err = Format(L"配置由更新版本创建（v%u > v%u），请升级 WinMsgRSS", version, kVersion);
        return false;
    }
    if (totalSize != data.size()) {
        err = Format(L"文件长度不一致（头部 %u，实际 %zu）", totalSize, data.size());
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
        if (type == kSectionConf) {
            ByteReader cr(payload, size);
            if (!ReadGlobal(cr, global)) {
                err = L"CONF 段解析失败";
                return false;
            }
            u32 feedCount = cr.U32();
            if (!cr.Ok() || feedCount > kMaxFeeds) {
                err = L"源数量异常";
                return false;
            }
            feeds.clear();
            feeds.reserve(feedCount);
            for (u32 fi = 0; fi < feedCount; ++fi) {
                FeedConfig f;
                if (!ReadFeed(cr, f)) {
                    err = L"源配置解析失败";
                    return false;
                }
                feeds.push_back(std::move(f));
            }
            if (cr.Ok() && cr.Remaining() >= 4) next_feed_id = cr.U32();
        } else if (type == kSectionStat) {
            ByteReader sr2(payload, size);
            u32 count = sr2.U32();
            if (!sr2.Ok() || count > kMaxFeeds) {
                err = L"状态段异常";
                return false;
            }
            stats.clear();
            stats.reserve(count);
            for (u32 si = 0; si < count; ++si) {
                FeedStat s;
                if (!ReadStat(sr2, s)) {
                    err = L"状态段解析失败";
                    return false;
                }
                stats.push_back(std::move(s));
            }
        }
        // 其它段（含未来的 HIST 段）忽略：需求 4.5 向前兼容
        pos += kSectionHeaderSize + size;
    }

    if (next_feed_id == 0) next_feed_id = 1;
    for (const auto& f : feeds)
        if (f.id >= next_feed_id) next_feed_id = f.id + 1;
    return true;
}

OpenStatus ConfigStore::Open(std::wstring& err) {
    Close();
    err.clear();
    const Paths& p = Paths::Get();

    // 需求 3.4：共享模式写 0（= 没有任何共享，等价 FILE_SHARE_NONE），后打开者直接失败，不重试。
    h_ = ::CreateFileW(p.config.c_str(), GENERIC_READ | GENERIC_WRITE, 0,
                       nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h_ == INVALID_HANDLE_VALUE) {
        DWORD e = ::GetLastError();
        if (e == ERROR_SHARING_VIOLATION || e == ERROR_LOCK_VIOLATION) {
            err = Format(L"配置文件正被另一个进程占用：%ls", p.config.c_str());
            return OpenStatus::SharingViolation;
        }
        err = Format(L"无法打开配置文件（错误 %lu）：%ls", e, p.config.c_str());
        return OpenStatus::IoError;
    }

    std::vector<u8> data;
    if (!ReadAll(data)) {
        err = Format(L"读取配置文件失败：%ls", p.config.c_str());
        Close();
        return OpenStatus::IoError;
    }

    global = GlobalConf{};
    feeds.clear();
    stats.clear();
    next_feed_id = 1;

    if (data.empty()) {
        // 首次运行（或文件被删）：生成默认配置并立即落盘。
        if (!Save(err)) {
            Close();
            return OpenStatus::IoError;
        }
        return OpenStatus::Ok;
    }

    std::wstring parseErr;
    bool tooNew = false;
    if (Parse(data, parseErr, tooNew)) return OpenStatus::Ok;
    if (tooNew) {
        err = parseErr;
        Close();
        return OpenStatus::VersionTooNew;
    }

    // —— 损坏：先保命备份原文件，再回退 .bak（需求 4.4：绝不静默丢数据）——
    std::wstring corruptPath = p.CorruptName(p.config);
    HANDLE cp = ::CreateFileW(corruptPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (cp != INVALID_HANDLE_VALUE) {
        WriteWholeFile(cp, data.data(), data.size(), nullptr);
        ::CloseHandle(cp);
    }

    global = GlobalConf{};
    feeds.clear();
    stats.clear();
    next_feed_id = 1;

    std::vector<u8> bak;
    DWORD bakErr = 0;
    std::wstring bakParseErr;
    if (ReadWholeFile(p.configBak, bak, &bakErr) && !bak.empty()) {
        bool bakTooNew = false;
        if (Parse(bak, bakParseErr, bakTooNew)) {
            // .bak 可以救回来：把恢复后的内容写回主文件（.bak 保持原样）。
            std::wstring werr;
            if (!WriteBytes(bak, werr)) {
                err = werr;
                Close();
                return OpenStatus::IoError;
            }
            err = Format(L"主配置损坏（%ls），已从 config.bak 恢复；原文件保留为 %ls",
                         parseErr.c_str(), corruptPath.c_str());
            return OpenStatus::Ok;
        }
    }

    // 连 .bak 也救不回来：重建默认配置，原文件已保留为 .corrupt-*。
    if (!Save(err)) {
        Close();
        return OpenStatus::IoError;
    }
    err = Format(L"配置损坏且无法从备份恢复（%ls），已重建默认配置；原文件保留为 %ls",
                 parseErr.c_str(), corruptPath.c_str());
    return OpenStatus::Ok;
}

bool ConfigStore::Save(std::wstring& err) {
    err.clear();
    if (h_ == INVALID_HANDLE_VALUE) {
        err = L"配置未打开";
        return false;
    }
    TrimSeen();
    std::vector<u8> data = Serialize();

    std::wstring bakErr;
    if (!CopyCurrentToBak()) {
        // 备份失败不阻断写入（可能只是 .bak 被杀软占用），但要让调用方看到。
        bakErr = L"写入 config.bak 失败（旧配置未能备份）";
    }
    if (!WriteBytes(data, err)) return false;
    if (!bakErr.empty()) err = bakErr;
    return true;
}

// ---------------------------------------------------------------- 辅助

FeedConfig* ConfigStore::FindFeed(std::wstring_view key) {
    return const_cast<FeedConfig*>(static_cast<const ConfigStore*>(this)->FindFeed(key));
}

const FeedConfig* ConfigStore::FindFeed(std::wstring_view key) const {
    std::wstring k = Trim(key);
    if (k.empty()) return nullptr;
    u64 id = 0;
    bool numeric = ToU64(k, id);
    if (numeric) {
        for (const auto& f : feeds)
            if (f.id == static_cast<u32>(id)) return &f;
    }
    for (const auto& f : feeds)
        if (IEquals(f.name, k)) return &f;
    return nullptr;
}

FeedStat* ConfigStore::FindStat(u32 feedId) {
    return const_cast<FeedStat*>(static_cast<const ConfigStore*>(this)->FindStat(feedId));
}

const FeedStat* ConfigStore::FindStat(u32 feedId) const {
    for (const auto& s : stats)
        if (s.feed_id == feedId) return &s;
    return nullptr;
}

FeedStat& ConfigStore::EnsureStat(u32 feedId) {
    if (FeedStat* s = FindStat(feedId)) return *s;
    stats.push_back(FeedStat{});
    stats.back().feed_id = feedId;
    return stats.back();
}

void ConfigStore::RemoveStat(u32 feedId) {
    for (auto it = stats.begin(); it != stats.end(); ++it) {
        if (it->feed_id == feedId) {
            stats.erase(it);
            return;
        }
    }
}

bool ConfigStore::FeedNameExists(std::wstring_view name, u32 exceptId) const {
    for (const auto& f : feeds) {
        if (f.id == exceptId) continue;
        if (IEquals(f.name, name)) return true;
    }
    return false;
}

std::wstring ConfigStore::MakeUniqueName(std::wstring_view base) const {
    std::wstring candidate(base);
    int suffix = 2;
    while (FeedNameExists(candidate)) {
        candidate = Format(L"%ls-%d", base.data(), suffix);
        ++suffix;
        if (suffix > 10000) break;
    }
    return candidate;
}

void ConfigStore::TrimSeen() {
    u32 limit = global.seen_limit ? global.seen_limit : 500;
    if (limit > 5000) limit = 5000;
    for (auto& s : stats) {
        if (s.seen.size() > limit)
            s.seen.erase(s.seen.begin(), s.seen.begin() + (s.seen.size() - limit));
    }
}

}  // namespace wmr
