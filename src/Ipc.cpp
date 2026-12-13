#include "Ipc.h"

#include <algorithm>
#include <vector>

#include "Log.h"
#include "Parse.h"
#include "Util.h"

namespace wmr {
namespace ipc {

namespace {

constexpr u32 kMagic = 0x43495057;  // 'WIPC'

void WriteHeader(std::vector<u8>& buf, u16 op, u32 status, u32 len, u32 seq, u32 flags) {
    auto put32 = [&](size_t off, u32 v) {
        for (int i = 0; i < 4; ++i) buf[off + i] = static_cast<u8>(v >> (8 * i));
    };
    put32(0, kMagic);
    buf[4] = static_cast<u8>(kProtocolVersion & 0xFF);
    buf[5] = static_cast<u8>(kProtocolVersion >> 8);
    buf[6] = static_cast<u8>(op & 0xFF);
    buf[7] = static_cast<u8>(op >> 8);
    put32(8, status);
    put32(12, len);
    put32(16, seq);
    put32(20, flags);
}

u32 ReadU32At(const u8* p) {
    return static_cast<u32>(p[0]) | (static_cast<u32>(p[1]) << 8) |
           (static_cast<u32>(p[2]) << 16) | (static_cast<u32>(p[3]) << 24);
}

u16 ReadU16At(const u8* p) {
    return static_cast<u16>(p[0] | (static_cast<u16>(p[1]) << 8));
}

// 分片阈值：单帧 payload 上限 64 KB，但为了不超过管道消息缓冲，按 16 KB 切。
constexpr size_t kSplitBytes = 16 * 1024;

}  // namespace

bool WriteFrameBlocking(HANDLE pipe, u16 op, u32 status, u32 seq, u32 flags,
                        const std::wstring& payload) {
    size_t bytes = payload.size() * sizeof(wchar_t);
    if (bytes > kMaxPayload) return false;
    std::vector<u8> buf(kFrameHeaderSize + bytes);
    WriteHeader(buf, op, status, static_cast<u32>(bytes), seq, flags);
    if (bytes) ::memcpy(buf.data() + kFrameHeaderSize, payload.data(), bytes);
    DWORD wrote = 0;
    if (!::WriteFile(pipe, buf.data(), static_cast<DWORD>(buf.size()), &wrote, nullptr))
        return false;
    return wrote == buf.size();
}

bool ReadFrameBlocking(HANDLE pipe, u16& op, u32& status, u32& seq, u32& flags,
                       std::wstring& payload) {
    payload.clear();
    std::vector<u8> buf(kFrameHeaderSize + kMaxPayload);
    DWORD got = 0;
    if (!::ReadFile(pipe, buf.data(), static_cast<DWORD>(buf.size()), &got, nullptr)) {
        // 消息模式的帧必须一次读完；ERROR_MORE_DATA 说明对端发了超长帧
        if (::GetLastError() == ERROR_MORE_DATA) return false;
        return false;
    }
    if (got < kFrameHeaderSize) return false;
    if (ReadU32At(buf.data()) != kMagic) return false;
    if (ReadU16At(buf.data() + 4) != kProtocolVersion) return false;
    op = ReadU16At(buf.data() + 6);
    status = ReadU32At(buf.data() + 8);
    u32 len = ReadU32At(buf.data() + 12);
    seq = ReadU32At(buf.data() + 16);
    flags = ReadU32At(buf.data() + 20);
    if (len > kMaxPayload || len + kFrameHeaderSize != got || (len % 2) != 0) return false;
    if (len) payload.assign(reinterpret_cast<const wchar_t*>(buf.data() + kFrameHeaderSize),
                            len / sizeof(wchar_t));
    return true;
}

// ================================================================ Server

Server::~Server() { Stop(); }

bool Server::Start(const std::wstring& pipeName, ExecHandler exec, StopHandler stop,
                   std::wstring& err) {
    Stop();
    name_ = pipeName;
    exec_ = std::move(exec);
    stop_ = std::move(stop);
    stopEvent_ = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!stopEvent_) {
        err = L"创建管道停止事件失败";
        return false;
    }
    // FILE_FLAG_FIRST_PIPE_INSTANCE：第二次启动时代码路径就应该失败，而不是抢到同名管道
    pipe_ = ::CreateNamedPipeW(
        name_.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE,
        PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
        1, kMaxPayload + 8192, kMaxPayload + 8192, 0, nullptr);
    if (pipe_ == INVALID_HANDLE_VALUE) {
        DWORD e = ::GetLastError();
        err = Format(L"创建命名管道失败（%lu）：%ls", e, name_.c_str());
        ::CloseHandle(stopEvent_);
        stopEvent_ = nullptr;
        return false;
    }
    thread_ = ::CreateThread(nullptr, 0, ThreadEntry, this, 0, nullptr);
    if (!thread_) {
        err = L"创建管道线程失败";
        ::CloseHandle(pipe_);
        pipe_ = INVALID_HANDLE_VALUE;
        ::CloseHandle(stopEvent_);
        stopEvent_ = nullptr;
        return false;
    }
    return true;
}

bool Server::Stop() {
    if (stopEvent_) ::SetEvent(stopEvent_);
    bool clean = true;
    if (thread_) {
        // 线程可能阻塞在 ConnectNamedPipe：自己连一次把它唤醒
        HANDLE wake = ::CreateFileW(name_.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                    OPEN_EXISTING, 0, nullptr);
        if (wake != INVALID_HANDLE_VALUE) ::CloseHandle(wake);
        if (::WaitForSingleObject(thread_, 5000) != WAIT_OBJECT_0) {
            // 还有命令在执行（例如 test 正在等慢源）：不能关数据文件，交给进程退出
            clean = false;
        } else {
            ::CloseHandle(thread_);
        }
        thread_ = nullptr;
    }
    if (pipe_ != INVALID_HANDLE_VALUE) {
        ::CloseHandle(pipe_);
        pipe_ = INVALID_HANDLE_VALUE;
    }
    if (stopEvent_) {
        ::CloseHandle(stopEvent_);
        stopEvent_ = nullptr;
    }
    return clean;
}

DWORD WINAPI Server::ThreadEntry(LPVOID self) {
    static_cast<Server*>(self)->ThreadMain();
    return 0;
}

void Server::ThreadMain() {
    // 管道线程会执行 test/add 之类命令，可能碰 WinRT/COM（Syndication、ShellLink）
    EnsureWinrtApartment();
    for (;;) {
        if (::WaitForSingleObject(stopEvent_, 0) == WAIT_OBJECT_0) break;

        BOOL ok = ::ConnectNamedPipe(pipe_, nullptr);
        DWORD e = ok ? 0 : ::GetLastError();
        bool connected = ok || e == ERROR_PIPE_CONNECTED;
        if (::WaitForSingleObject(stopEvent_, 0) == WAIT_OBJECT_0) break;
        if (!connected) {
            // ERROR_NO_DATA：上一个客户端刚断开又没接上，重建连接状态再来
            if (e == ERROR_NO_DATA) {
                ::DisconnectNamedPipe(pipe_);
                continue;
            }
            LogF(LogLevel::Warn, L"ipc", L"ConnectNamedPipe 失败（%lu）", e);
            break;
        }

        ServeClient();
        ::FlushFileBuffers(pipe_);
        ::DisconnectNamedPipe(pipe_);
    }
}

void Server::ServeClient() {
    for (;;) {
        u16 op = 0;
        u32 status = 0;
        u32 seq = 0;
        u32 flags = 0;
        std::wstring payload;
        if (!ReadFrameBlocking(pipe_, op, status, seq, flags, payload)) return;

        if (op == kStop) {
            WriteResponse(seq, 0, L"已停止");
            if (stop_) stop_();
            return;
        }
        if (op == kPing) {
            WriteResponse(seq, 0, L"pong");
            continue;
        }
        if (op != kExec) {
            WriteResponse(seq, 7, L"未知操作码");
            return;
        }
        ExecResult result = exec_ ? exec_(payload) : ExecResult{1, L"内部错误：无命令处理器"};
        if (!WriteResponse(seq, static_cast<u32>(result.code), result.out)) return;
    }
}

bool Server::WriteResponse(u32 seq, u32 status, std::wstring_view text) {
    if (text.empty()) return WriteFrameBlocking(pipe_, kExec, status, seq, 0, L"");
    size_t pos = 0;
    while (pos < text.size()) {
        size_t chunkChars = std::min<size_t>(text.size() - pos, kSplitBytes / sizeof(wchar_t));
        bool more = pos + chunkChars < text.size();
        if (!WriteFrameBlocking(pipe_, kExec, status, seq, more ? kFlagMore : 0,
                                std::wstring(text.substr(pos, chunkChars)))) {
            return false;
        }
        pos += chunkChars;
    }
    return true;
}

// ================================================================ Client

Client::~Client() { Close(); }

void Client::Close() {
    if (pipe_ != INVALID_HANDLE_VALUE) {
        ::CancelIoEx(pipe_, nullptr);
        ::CloseHandle(pipe_);
        pipe_ = INVALID_HANDLE_VALUE;
    }
    if (event_) {
        ::CloseHandle(event_);
        event_ = nullptr;
    }
}

bool Client::Connect(const std::wstring& pipeName, u32 timeoutMs, std::wstring& err) {
    Close();
    if (timeoutMs == 0) timeoutMs = 2000;  // 需求 3.2：连接重试 ≤ 2 秒
    // 管道忙意味着另一个客户端正占用运行者：需求 3.7 要求立即失败，所以只等很短一下
    const u32 busyWaitMs = std::min<u32>(timeoutMs, 300);
    u64 start = ::GetTickCount64();
    for (;;) {
        pipe_ = ::CreateFileW(pipeName.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                              OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
        if (pipe_ != INVALID_HANDLE_VALUE) break;
        DWORD e = ::GetLastError();
        if (e == ERROR_PIPE_BUSY) {
            if (::GetTickCount64() - start >= busyWaitMs) {
                err = L"另一个客户端正在使用（管道忙）";
                return false;
            }
            ::WaitNamedPipeW(pipeName.c_str(), 50);
            continue;
        }
        if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PIPE_NOT_CONNECTED) {
            err = L"运行者存在但管道不可用";
        } else {
            err = Format(L"连接运行者失败（%lu）", e);
        }
        pipe_ = INVALID_HANDLE_VALUE;
        return false;
    }
    event_ = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!event_) {
        err = L"创建 I/O 事件失败";
        Close();
        return false;
    }
    DWORD mode = PIPE_READMODE_MESSAGE;
    if (!::SetNamedPipeHandleState(pipe_, &mode, nullptr, nullptr)) {
        err = Format(L"设置管道读模式失败（%lu）", ::GetLastError());
        Close();
        return false;
    }
    return true;
}

bool Client::WriteFrame(u16 op, u32 status, u32 seq, u32 flags, std::wstring_view payload,
                        u32 timeoutMs, std::wstring& err) {
    size_t bytes = payload.size() * sizeof(wchar_t);
    if (bytes > kMaxPayload) {
        err = L"命令过长";
        return false;
    }
    std::vector<u8> buf(kFrameHeaderSize + bytes);
    WriteHeader(buf, op, status, static_cast<u32>(bytes), seq, flags);
    if (bytes) ::memcpy(buf.data() + kFrameHeaderSize, payload.data(), bytes);

    OVERLAPPED ov{};
    ov.hEvent = event_;
    ::ResetEvent(event_);
    if (!::WriteFile(pipe_, buf.data(), static_cast<DWORD>(buf.size()), nullptr, &ov)) {
        DWORD e = ::GetLastError();
        if (e != ERROR_IO_PENDING) {
            err = Format(L"发送请求失败（%lu）", e);
            return false;
        }
    }
    DWORD wait = ::WaitForSingleObject(event_, timeoutMs);
    if (wait != WAIT_OBJECT_0) {
        ::CancelIoEx(pipe_, &ov);
        err = Format(L"请求超时（%u ms）", timeoutMs);
        return false;
    }
    DWORD wrote = 0;
    if (!::GetOverlappedResult(pipe_, &ov, &wrote, FALSE) || wrote != buf.size()) {
        err = Format(L"发送请求失败（%lu）", ::GetLastError());
        return false;
    }
    return true;
}

bool Client::ReadFrame(u16& op, u32& status, u32& seq, u32& flags, std::wstring& payload,
                       u32 timeoutMs, std::wstring& err) {
    payload.clear();
    std::vector<u8> buf(kFrameHeaderSize + kMaxPayload);
    OVERLAPPED ov{};
    ov.hEvent = event_;
    ::ResetEvent(event_);
    if (!::ReadFile(pipe_, buf.data(), static_cast<DWORD>(buf.size()), nullptr, &ov)) {
        DWORD e = ::GetLastError();
        if (e != ERROR_IO_PENDING) {
            err = (e == ERROR_BROKEN_PIPE || e == ERROR_PIPE_NOT_CONNECTED)
                      ? L"运行者已断开连接"
                      : Format(L"读取响应失败（%lu）", e);
            return false;
        }
    }
    DWORD wait = ::WaitForSingleObject(event_, timeoutMs);
    if (wait != WAIT_OBJECT_0) {
        ::CancelIoEx(pipe_, &ov);
        err = Format(L"等待响应超时（%u ms）", timeoutMs);
        return false;
    }
    DWORD got = 0;
    if (!::GetOverlappedResult(pipe_, &ov, &got, FALSE)) {
        DWORD e = ::GetLastError();
        // 帧超过我们给的缓冲：协议错误（需求 3.6 退出码 7）
        err = (e == ERROR_MORE_DATA) ? L"响应帧过大（协议错误）"
                                     : Format(L"读取响应失败（%lu）", e);
        return false;
    }
    if (got < kFrameHeaderSize || ReadU32At(buf.data()) != kMagic ||
        ReadU16At(buf.data() + 4) != kProtocolVersion) {
        err = L"响应帧格式错误（协议错误）";
        return false;
    }
    op = ReadU16At(buf.data() + 6);
    status = ReadU32At(buf.data() + 8);
    u32 len = ReadU32At(buf.data() + 12);
    seq = ReadU32At(buf.data() + 16);
    flags = ReadU32At(buf.data() + 20);
    if (len > kMaxPayload || len + kFrameHeaderSize != got || (len % 2) != 0) {
        err = L"响应帧长度错误（协议错误）";
        return false;
    }
    if (len) payload.assign(reinterpret_cast<const wchar_t*>(buf.data() + kFrameHeaderSize),
                            len / sizeof(wchar_t));
    return true;
}

bool Client::Exec(const std::wstring& cmd, u32 timeoutMs, ExecResult& out, std::wstring& err) {
    out.code = 0;
    out.out.clear();
    const u32 seq = ++seq_;
    if (!WriteFrame(kExec, 0, seq, 0, cmd, timeoutMs, err)) return false;
    for (;;) {
        u16 op = 0;
        u32 status = 0;
        u32 rseq = 0;
        u32 flags = 0;
        std::wstring payload;
        if (!ReadFrame(op, status, rseq, flags, payload, timeoutMs, err)) return false;
        if (rseq != seq) {
            err = L"响应序号不匹配（协议错误）";
            return false;
        }
        out.code = static_cast<int>(status);
        out.out.append(payload);
        if (!(flags & kFlagMore)) break;
    }
    return true;
}

bool Client::RequestStop(u32 timeoutMs, std::wstring& err) {
    const u32 seq = ++seq_;
    if (!WriteFrame(kStop, 0, seq, 0, L"", timeoutMs, err)) return false;
    u16 op = 0;
    u32 status = 0;
    u32 rseq = 0;
    u32 flags = 0;
    std::wstring payload;
    if (!ReadFrame(op, status, rseq, flags, payload, timeoutMs, err)) return false;
    if (rseq != seq) {
        err = L"响应序号不匹配（协议错误）";
        return false;
    }
    return true;
}

}  // namespace ipc
}  // namespace wmr
