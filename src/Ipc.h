// Ipc.h —— 命名管道与帧协议（需求 3.7）。
//
// 设计原则：客户端不解析配置、不渲染数据，把原始命令行文本发给运行者，
// 运行者用同一套命令处理器执行并回传已渲染文本。这样本地模式与管道模式
// 共用同一份实现，只替换存储后端。
#pragma once

#include <windows.h>

#include <functional>
#include <string>

#include "Util.h"

namespace wmr {

// 命令执行结果：code 映射到退出码，out 是已渲染好的文本。
struct ExecResult {
    int code = 0;
    std::wstring out;
};

namespace ipc {

constexpr u16 kProtocolVersion = 1;
constexpr u32 kMaxPayload = 64 * 1024;        // 单帧 payload 上限（需求 3.7）
constexpr size_t kFrameHeaderSize = 24;
constexpr u32 kFlagMore = 1;                  // bit0：响应分片，还有后续帧

enum Op : u16 {
    kPing = 1,
    kExec = 2,
    kStop = 3,
};

class Server {
public:
    using ExecHandler = std::function<ExecResult(const std::wstring& cmd)>;
    using StopHandler = std::function<void()>;

    Server() = default;
    ~Server();
    Server(const Server&) = delete;
    Server& operator=(const Server&) = delete;

    bool Start(const std::wstring& pipeName, ExecHandler exec, StopHandler stop,
               std::wstring& err);
    // 返回管道线程是否在超时内干净退出（false = 有命令还在跑，调用方不要关数据文件）
    bool Stop();
    bool IsRunning() const { return thread_ != nullptr; }

private:
    static DWORD WINAPI ThreadEntry(LPVOID self);
    void ThreadMain();
    void ServeClient();
    bool WriteResponse(u32 seq, u32 status, std::wstring_view text);

    std::wstring name_;
    HANDLE pipe_ = INVALID_HANDLE_VALUE;
    HANDLE thread_ = nullptr;
    HANDLE stopEvent_ = nullptr;
    ExecHandler exec_;
    StopHandler stop_;
};

class Client {
public:
    Client() = default;
    ~Client();
    Client(const Client&) = delete;
    Client& operator=(const Client&) = delete;

    // 连接失败时 err 说明原因；管道忙 → "另一个客户端正在使用"
    bool Connect(const std::wstring& pipeName, u32 timeoutMs, std::wstring& err);
    void Close();
    bool IsOpen() const { return pipe_ != INVALID_HANDLE_VALUE; }

    // 发送 EXEC 并读完所有分片，返回结果码与完整文本。
    bool Exec(const std::wstring& cmd, u32 timeoutMs, ExecResult& out, std::wstring& err);
    // 发送 STOP 并等运行者确认（真正退出由调用方等互斥释放）。
    bool RequestStop(u32 timeoutMs, std::wstring& err);

private:
    bool WriteFrame(u16 op, u32 status, u32 seq, u32 flags, std::wstring_view payload,
                    u32 timeoutMs, std::wstring& err);
    bool ReadFrame(u16& op, u32& status, u32& seq, u32& flags, std::wstring& payload,
                   u32 timeoutMs, std::wstring& err);

    HANDLE pipe_ = INVALID_HANDLE_VALUE;
    HANDLE event_ = nullptr;
    u32 seq_ = 0;
};

// 仅测试/诊断用
bool WriteFrameBlocking(HANDLE pipe, u16 op, u32 status, u32 seq, u32 flags,
                        const std::wstring& payload);
bool ReadFrameBlocking(HANDLE pipe, u16& op, u32& status, u32& seq, u32& flags,
                       std::wstring& payload);

}  // namespace ipc
}  // namespace wmr
