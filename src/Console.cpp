#include "Console.h"

#include <algorithm>

#include "Util.h"

namespace wmr {

std::wstring RenderTable(const std::vector<std::wstring>& headers,
                         const std::vector<std::vector<std::wstring>>& rows,
                         const std::vector<size_t>& maxWidths) {
    size_t cols = headers.size();
    if (cols == 0) return {};
    std::vector<size_t> widths(cols, 0);
    std::vector<std::vector<std::wstring>> cells;
    cells.reserve(rows.size());
    for (const auto& row : rows) {
        std::vector<std::wstring> line(cols);
        for (size_t c = 0; c < cols; ++c) {
            line[c] = c < row.size() ? row[c] : std::wstring();
        }
        cells.push_back(std::move(line));
    }
    for (size_t c = 0; c < cols; ++c) {
        widths[c] = DisplayWidth(headers[c]);
        for (const auto& line : cells) widths[c] = std::max(widths[c], DisplayWidth(line[c]));
        if (c < maxWidths.size() && maxWidths[c] > 0) widths[c] = std::min(widths[c], maxWidths[c]);
    }

    auto renderRow = [&](const std::vector<std::wstring>& line) {
        std::wstring out;
        for (size_t c = 0; c < cols; ++c) {
            if (c) out.append(L"  ");
            std::wstring cell = TruncateDisplay(line[c], widths[c]);
            out.append(PadRight(cell, widths[c]));
        }
        // 去掉行尾空白，重定向到文件时更干净
        while (!out.empty() && out.back() == L' ') out.pop_back();
        return out;
    };

    std::wstring out = renderRow(headers);
    // 表头分隔线：用等宽减号，控制台与重定向文本都整齐
    size_t total = DisplayWidth(out);
    out.append(L"\r\n");
    out.append(std::wstring(total, L'-'));
    for (const auto& line : cells) {
        out.append(L"\r\n");
        out.append(renderRow(line));
    }
    return out;
}

// ================================================================ Console

namespace {

bool HandleIsConsole(HANDLE h) {
    DWORD mode = 0;
    return h != INVALID_HANDLE_VALUE && h != nullptr && ::GetConsoleMode(h, &mode) != 0;
}

HANDLE OpenConOut() {
    return ::CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE,
                         FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0,
                         nullptr);
}

HANDLE OpenConIn() {
    return ::CreateFileW(L"CONIN$", GENERIC_READ | GENERIC_WRITE,
                         FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0,
                         nullptr);
}

}  // namespace

bool Console::Init(bool isRunner) {
    // 1) 启动者已经给了能用的 stdin/stdout（cmd/PowerShell 重定向、管道）
    HANDLE out = ::GetStdHandle(STD_OUTPUT_HANDLE);
    HANDLE in = ::GetStdHandle(STD_INPUT_HANDLE);
    auto usable = [](HANDLE h) {
        return h != nullptr && h != INVALID_HANDLE_VALUE &&
               ::GetFileType(h) != FILE_TYPE_UNKNOWN;
    };
    if (usable(out) || usable(in)) {
        out_ = usable(out) ? out : INVALID_HANDLE_VALUE;
        in_ = usable(in) ? in : INVALID_HANDLE_VALUE;
        outIsConsole_ = HandleIsConsole(out_);
        inIsConsole_ = HandleIsConsole(in_);
        kind_ = Kind::Inherited;
        return true;
    }

    // 2) 从 cmd/PowerShell 启动：接管父进程的控制台，并重新打开 CONIN$/CONOUT$
    if (::AttachConsole(ATTACH_PARENT_PROCESS)) {
        out_ = OpenConOut();
        in_ = OpenConIn();
        outIsConsole_ = HandleIsConsole(out_);
        inIsConsole_ = HandleIsConsole(in_);
        if (out_ != INVALID_HANDLE_VALUE || in_ != INVALID_HANDLE_VALUE) {
            kind_ = Kind::Attached;
            return true;
        }
    }

    // 3) 从资源管理器/lnk 双击：只有客户端才自建控制台。
    //    --run 常驻后台，绝不允许挂一个黑框（需求 3.5）。
    if (isRunner) {
        kind_ = Kind::None;
        return false;
    }
    if (!::AllocConsole()) {
        kind_ = Kind::None;
        return false;
    }
    ::SetConsoleTitleW(L"WinMsgRSS");
    out_ = OpenConOut();
    in_ = OpenConIn();
    outIsConsole_ = HandleIsConsole(out_);
    inIsConsole_ = HandleIsConsole(in_);
    kind_ = Kind::Allocated;
    return true;
}

void Console::WriteRaw(std::wstring_view text) {
    if (text.empty() || out_ == INVALID_HANDLE_VALUE) return;
    if (outIsConsole_) {
        size_t done = 0;
        while (done < text.size()) {
            DWORD chunk = static_cast<DWORD>(std::min<size_t>(text.size() - done, 8192));
            DWORD wrote = 0;
            if (!::WriteConsoleW(out_, text.data() + done, chunk, &wrote, nullptr)) {
                // 句柄已失效（控制台被关）→ 静默降级，别在退出路径上抛异常
                return;
            }
            done += wrote;
        }
        return;
    }
    // 重定向到文件/管道：自动 UTF-8（需求 14.3）
    std::string utf8 = WideToUtf8(text);
    size_t done = 0;
    while (done < utf8.size()) {
        DWORD chunk = static_cast<DWORD>(std::min<size_t>(utf8.size() - done, 1u << 20));
        DWORD wrote = 0;
        if (!::WriteFile(out_, utf8.data() + done, chunk, &wrote, nullptr) || wrote == 0) return;
        done += wrote;
    }
}

void Console::Write(std::wstring_view text) {
    // 统一换行：命令层回传的文本里零散 '\n' 在 conhost 里只会下移不回行首
    std::wstring normalized;
    normalized.reserve(text.size() + 8);
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == L'\n' && (i == 0 || text[i - 1] != L'\r')) normalized.push_back(L'\r');
        normalized.push_back(text[i]);
    }
    WriteRaw(normalized);
}

void Console::WriteLine(std::wstring_view text) {
    Write(text);
    WriteRaw(L"\r\n");
}

void Console::Flush() {
    if (out_ != INVALID_HANDLE_VALUE) ::FlushFileBuffers(out_);
}

bool Console::ReadLineRedirected(std::wstring& out) {
    out.clear();
    if (in_ == INVALID_HANDLE_VALUE) return false;
    std::string bytes;
    for (;;) {
        char ch = 0;
        DWORD got = 0;
        if (!::ReadFile(in_, &ch, 1, &got, nullptr) || got == 0) {
            if (bytes.empty()) return false;
            break;
        }
        if (ch == '\n') break;
        if (ch == '\r') continue;
        bytes.push_back(ch);
    }
    // 先按 UTF-8 严格解码，失败再按系统 ANSI（与解析器同一套兜底思路）
    int need = ::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data(),
                                     static_cast<int>(bytes.size()), nullptr, 0);
    if (need > 0 || bytes.empty()) {
        out = Utf8ToWide(bytes);
    } else {
        out = AnsiToWide(bytes, CP_ACP);
    }
    return true;
}

bool Console::ReadLineEditor(std::wstring_view prompt, std::wstring& out) {
    out.clear();
    std::wstring buffer;
    size_t cursor = 0;
    size_t histIndex = history_.size();
    std::wstring savedInput;
    bool eof = false;
    DWORD origMode = 0;
    bool restored = false;
    if (::GetConsoleMode(in_, &origMode)) {
        // 关掉 ENABLE_PROCESSED_INPUT，Ctrl+C 才会作为按键事件送到我们手里
        ::SetConsoleMode(in_, origMode & ~ENABLE_PROCESSED_INPUT);
        restored = true;
    }
    WriteRaw(prompt);
    lastLineWidth_ = DisplayWidth(prompt);

    for (;;) {
        INPUT_RECORD rec;
        DWORD read = 0;
        if (!::ReadConsoleInputW(in_, &rec, 1, &read) || read == 0) {
            eof = true;
            break;
        }
        if (rec.EventType == WINDOW_BUFFER_SIZE_EVENT) {
            RedrawLine(prompt, buffer, cursor);
            continue;
        }
        if (rec.EventType != KEY_EVENT || !rec.Event.KeyEvent.bKeyDown) continue;

        const KEY_EVENT_RECORD& k = rec.Event.KeyEvent;
        wchar_t ch = k.uChar.UnicodeChar;
        WORD vk = k.wVirtualKeyCode;
        bool ctrl = (k.dwControlKeyState & (LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED)) != 0;

        if (ctrl && (vk == 'C')) {
            WriteRaw(L"^C\r\n");
            buffer.clear();
            cursor = 0;
            out.clear();
            eof = false;
            break;
        }
        if (ctrl && (vk == 'Z')) {
            eof = true;
            break;
        }
        if (vk == VK_RETURN) {
            WriteRaw(L"\r\n");
            out = buffer;
            break;
        }
        if (vk == VK_BACK) {
            if (cursor > 0) {
                size_t erase = 1;
                // 别把代理对拆成半个
                if (cursor >= 2 && buffer[cursor - 1] >= 0xDC00 &&
                    buffer[cursor - 1] <= 0xDFFF && buffer[cursor - 2] >= 0xD800 &&
                    buffer[cursor - 2] <= 0xDBFF)
                    erase = 2;
                buffer.erase(cursor - erase, erase);
                cursor -= erase;
            }
        } else if (vk == VK_DELETE) {
            if (cursor < buffer.size()) buffer.erase(cursor, 1);
        } else if (vk == VK_LEFT) {
            if (cursor > 0) --cursor;
        } else if (vk == VK_RIGHT) {
            if (cursor < buffer.size()) ++cursor;
        } else if (vk == VK_HOME) {
            cursor = 0;
        } else if (vk == VK_END) {
            cursor = buffer.size();
        } else if (vk == VK_UP) {
            if (!history_.empty()) {
                if (histIndex == history_.size()) savedInput = buffer;
                if (histIndex > 0) --histIndex;
                buffer = history_[histIndex];
                cursor = buffer.size();
            }
        } else if (vk == VK_DOWN) {
            if (histIndex < history_.size()) {
                ++histIndex;
                if (histIndex == history_.size()) {
                    buffer = savedInput;
                } else {
                    buffer = history_[histIndex];
                }
                cursor = buffer.size();
            }
        } else if (ch >= 0x20 && ch != 0x7F) {
            if (cursor >= buffer.size()) {
                buffer.push_back(ch);
                ++cursor;
            } else {
                buffer.insert(buffer.begin() + static_cast<ptrdiff_t>(cursor), ch);
                ++cursor;
            }
        }
        RedrawLine(prompt, buffer, cursor);
    }

    if (restored) ::SetConsoleMode(in_, origMode);
    if (eof) return false;
    return true;
}

void Console::RedrawLine(std::wstring_view prompt, std::wstring_view buffer,
                         size_t cursor) {
    // 不用 VT 序列：\r 回到行首，补空格擦掉上一次的残留，再重画到光标位置。
    // Windows 10 的 conhost 新版支持 VT，但这里对老控制台也成立。
    size_t width = DisplayWidth(prompt) + DisplayWidth(buffer);
    std::wstring line = L"\r";
    line.append(prompt);
    line.append(buffer);
    if (lastLineWidth_ > width) line.append(lastLineWidth_ - width, L' ');
    line.append(L"\r");
    line.append(prompt);
    line.append(buffer.substr(0, std::min(cursor, buffer.size())));
    WriteRaw(line);
    lastLineWidth_ = width;
}

bool Console::ReadLine(std::wstring& out) {
    if (in_ == INVALID_HANDLE_VALUE) return false;
    if (inIsConsole_) return ReadLineEditor(L"> ", out);
    return ReadLineRedirected(out);
}

void Console::RunRepl(std::wstring_view banner, const LineHandler& handler) {
    if (!banner.empty()) WriteLine(banner);
    for (;;) {
        std::wstring line;
        if (!ReadLine(line)) break;
        std::wstring trimmed = Trim(line);
        if (!trimmed.empty()) {
            if (history_.empty() || history_.back() != line) history_.push_back(line);
            if (history_.size() > 200) history_.erase(history_.begin());
        }
        if (!handler(line)) break;
    }
}

void Console::WaitForKeyIfOwned() {
    if (kind_ != Kind::Allocated || in_ == INVALID_HANDLE_VALUE) return;
    WriteRaw(L"\r\n按任意键退出...");
    ::FlushConsoleInputBuffer(in_);
    INPUT_RECORD rec;
    DWORD read = 0;
    // 等一个"按下"事件；忽略鼠标移动之类
    for (;;) {
        if (!::ReadConsoleInputW(in_, &rec, 1, &read) || read == 0) return;
        if (rec.EventType == KEY_EVENT && rec.Event.KeyEvent.bKeyDown) return;
    }
}

}  // namespace wmr
