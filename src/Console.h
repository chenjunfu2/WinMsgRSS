// Console.h —— 控制台接入、REPL、表格渲染（需求 3.5 / 10.5 / 14.3）。
//
// 关键点：
//  - 双击 exe（无 --run）必须 AllocConsole 进 REPL，而不是提示"请用命令行"；
//  - --run 绝不创建任何窗口；
//  - 表格列宽按显示宽度算（全角 = 2），否则中文必然错位；
//  - 输出重定向到文件时自动转 UTF-8（需求 14.3）。
#pragma once

#include <windows.h>

#include <functional>
#include <string>
#include <vector>

namespace wmr {

// 列宽按显示宽度计算；maxWidths 非 0 时限制该列最大宽度（超出截断并加 …）。
std::wstring RenderTable(const std::vector<std::wstring>& headers,
                         const std::vector<std::vector<std::wstring>>& rows,
                         const std::vector<size_t>& maxWidths = {});

class Console {
public:
    enum class Kind {
        None,        // 无控制台（--run 失败路径 / 纯后台）
        Inherited,   // 复用启动者给的句柄
        Attached,    // AttachConsole(父进程)
        Allocated,   // AllocConsole 自建（双击场景）
    };

    // 按需求 3.5 的三步判定接入控制台。isRunner=true 时绝不 AllocConsole。
    bool Init(bool isRunner);
    Kind Mode() const { return kind_; }
    bool HasConsole() const { return kind_ != Kind::None; }
    bool OwnsConsole() const { return kind_ == Kind::Allocated; }

    void Write(std::wstring_view text);
    void WriteLine(std::wstring_view text = {});
    void Flush();

    // REPL：逐行读，handler 返回 false 退出。自动处理 ↑/↓ 历史与 EOF。
    using LineHandler = std::function<bool(const std::wstring& line)>;
    void RunRepl(std::wstring_view banner, const LineHandler& handler);

    // 仅 AllocConsole 路径：退出前等一次按键，避免窗口一闪而过。
    void WaitForKeyIfOwned();

private:
    bool ReadLine(std::wstring& out);
    bool ReadLineEditor(std::wstring_view prompt, std::wstring& out);
    bool ReadLineRedirected(std::wstring& out);
    void RedrawLine(std::wstring_view prompt, std::wstring_view buffer, size_t cursor);
    void WriteRaw(std::wstring_view text);

    HANDLE out_ = INVALID_HANDLE_VALUE;
    HANDLE in_ = INVALID_HANDLE_VALUE;
    Kind kind_ = Kind::None;
    bool outIsConsole_ = false;
    bool inIsConsole_ = false;
    size_t lastLineWidth_ = 0;
    std::vector<std::wstring> history_;
};

}  // namespace wmr
