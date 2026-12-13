// 先引 windows.h：下面的 propkey.h / shlobj.h 依赖 GUID/EXTERN_C/PROPERTYKEY 定义
#include <windows.h>

#include "Notify.h"

#include <propkey.h>
#include <propvarutil.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <winrt/Windows.Data.Xml.Dom.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.UI.Notifications.h>

#include <chrono>

#include "Parse.h"
#include "Util.h"

#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")

namespace wmr {

namespace {

constexpr wchar_t kAumid[] = L"WinMsgRSS";
constexpr wchar_t kAumidKey[] = L"Software\\Classes\\AppUserModelId\\WinMsgRSS";

std::wstring XmlEscape(std::wstring_view s) {
    std::wstring out;
    out.reserve(s.size() + 16);
    for (wchar_t c : s) {
        switch (c) {
            case L'&':
                out.append(L"&amp;");
                break;
            case L'<':
                out.append(L"&lt;");
                break;
            case L'>':
                out.append(L"&gt;");
                break;
            case L'"':
                out.append(L"&quot;");
                break;
            case L'\'':
                out.append(L"&apos;");
                break;
            default:
                // XML 1.0 不允许控制字符；直接丢掉，否则 LoadXml 抛异常
                if (c < 0x20 && c != L'\t') break;
                out.push_back(c);
                break;
        }
    }
    return out;
}

// Toast 模板：ToastText02 = 标题行 + 正文行（需求 9.2）
std::wstring BuildToastXml(const NotifyMessage& m) {
    std::wstring title = m.title;
    if (title.size() > 120) {
        title.resize(119);
        title.push_back(L'…');
    }
    std::wstring body = m.body;
    if (body.size() > 200) {
        body.resize(199);
        body.push_back(L'…');
    }

    std::wstring xml = L"<toast";
    if (!m.launch.empty()) {
        // activationType=protocol 让 shell 直接调默认浏览器，不需要自建 COM 激活服务器
        xml.append(L" activationType=\"protocol\" launch=\"");
        xml.append(XmlEscape(m.launch));
        xml.append(L"\"");
    }
    xml.append(L"><visual><binding template=\"ToastText02\"><text id=\"1\">");
    xml.append(XmlEscape(title));
    xml.append(L"</text><text id=\"2\">");
    xml.append(XmlEscape(body));
    xml.append(L"</text></binding></visual>");
    if (m.suppressPopup) xml.append(L"<audio silent=\"true\"/>");
    xml.append(L"</toast>");
    return xml;
}

std::wstring StartMenuProgramsDir() {
    // 需求 9.1 给的就是 %APPDATA%\Microsoft\Windows\Start Menu\Programs；
    // 直接用环境变量（比 SHGetKnownFolderPath 少一堆 GUID/头依赖），失败再退回 CSIDL。
    wchar_t buf[MAX_PATH]{};
    DWORD n = ::GetEnvironmentVariableW(L"APPDATA", buf, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        return JoinPath(std::wstring(buf, n), L"Microsoft\\Windows\\Start Menu\\Programs");
    }
    wchar_t path[MAX_PATH]{};
    if (SUCCEEDED(::SHGetFolderPathW(nullptr, CSIDL_PROGRAMS, nullptr, SHGFP_TYPE_CURRENT,
                                     path))) {
        return path;
    }
    return {};
}

std::wstring ShortcutPath() {
    std::wstring dir = StartMenuProgramsDir();
    if (dir.empty()) return {};
    return JoinPath(dir, L"WinMsgRSS.lnk");
}

bool ShortcutTargetsExe(const std::wstring& lnk, const std::wstring& exe) {
    IShellLinkW* link = nullptr;
    if (FAILED(::CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_PPV_ARGS(&link)))) {
        return false;
    }
    bool same = false;
    IPersistFile* file = nullptr;
    if (SUCCEEDED(link->QueryInterface(IID_PPV_ARGS(&file)))) {
        if (SUCCEEDED(file->Load(lnk.c_str(), STGM_READ))) {
            wchar_t buf[MAX_PATH] = {};
            if (SUCCEEDED(link->GetPath(buf, MAX_PATH, nullptr, SLGP_RAWPATH))) {
                same = IEquals(buf, exe);
            }
        }
        file->Release();
    }
    link->Release();
    return same;
}

bool CreateShortcut(const std::wstring& lnk, const std::wstring& exe, std::wstring& err) {
    IShellLinkW* link = nullptr;
    HRESULT hr = ::CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER,
                                    IID_PPV_ARGS(&link));
    if (FAILED(hr)) {
        err = Format(L"创建 ShellLink 失败（0x%08X）", static_cast<unsigned int>(hr));
        return false;
    }
    link->SetPath(exe.c_str());
    link->SetArguments(L"--run");
    link->SetDescription(L"WinMsgRSS 后台 RSS 通知器");

    bool ok = false;
    IPropertyStore* store = nullptr;
    if (SUCCEEDED(link->QueryInterface(IID_PPV_ARGS(&store)))) {
        PROPVARIANT pv;
        ::PropVariantInit(&pv);
        // 快捷方式的 AUMID 必须与 ToastNotificationManager::CreateToastNotifier 用的一致
        if (SUCCEEDED(::InitPropVariantFromString(kAumid, &pv))) {
            store->SetValue(PKEY_AppUserModel_ID, pv);
            ::PropVariantClear(&pv);
        }
        store->Commit();
        store->Release();
    }

    IPersistFile* file = nullptr;
    if (SUCCEEDED(link->QueryInterface(IID_PPV_ARGS(&file)))) {
        hr = file->Save(lnk.c_str(), TRUE);
        file->Release();
        if (FAILED(hr)) {
            err = Format(L"写入快捷方式失败（0x%08X）：%ls", static_cast<unsigned int>(hr),
                         lnk.c_str());
        } else {
            ok = true;
        }
    } else {
        err = L"获取 IPersistFile 失败";
    }
    link->Release();
    return ok;
}

}  // namespace

bool RegisterAumid(const Paths& paths, std::wstring& err) {
    EnsureWinrtApartment();
    err.clear();
    bool ok = true;
    auto note = [&](std::wstring text) {
        if (!err.empty()) err.append(L"；");
        err.append(text);
        ok = false;
    };

    // 1) HKCU\Software\Classes\AppUserModelId\WinMsgRSS（用户级，免管理员）
    // 注册表项与快捷方式缺一不可；但这两步互不依赖，任一步失败也把另一步做完，
    // 这样下一次启动还有机会补上（幂等）。
    HKEY key = nullptr;
    LONG rc = ::RegCreateKeyExW(HKEY_CURRENT_USER, kAumidKey, 0, nullptr, 0, KEY_SET_VALUE,
                                nullptr, &key, nullptr);
    if (rc != ERROR_SUCCESS) {
        note(Format(L"写注册表失败（%ld）", rc));
    } else {
        auto setSz = [&](const wchar_t* name, const std::wstring& value) {
            ::RegSetValueExW(key, name, 0, REG_SZ,
                             reinterpret_cast<const BYTE*>(value.c_str()),
                             static_cast<DWORD>((value.size() + 1) * sizeof(wchar_t)));
        };
        setSz(L"DisplayName", L"WinMsgRSS");
        setSz(L"IconUri", paths.exePath);
        ::RegCloseKey(key);
    }

    // 2) 开始菜单快捷方式（Windows 10 要求 Toast 的 AUMID 有对应快捷方式）
    std::wstring lnk = ShortcutPath();
    if (lnk.empty()) {
        note(L"无法定位开始菜单目录");
        return false;
    }
    if (FileExists(lnk) && ShortcutTargetsExe(lnk, paths.exePath))
        return ok;  // 已存在且指向当前 exe
    // 不存在或程序被移动过：创建/重建（需求 9.1 第 3 条）
    std::wstring shortcutErr;
    if (!CreateShortcut(lnk, paths.exePath, shortcutErr)) note(shortcutErr);
    return ok;
}

bool UnregisterAumid(const Paths& paths, std::wstring& err) {
    err.clear();
    bool ok = true;
    // 两个清理项互不依赖：一个失败也要把另一个做完，否则残留项会让下次注册"看似成功其实没生效"
    LONG rc = ::RegDeleteTreeW(HKEY_CURRENT_USER, kAumidKey);
    if (rc != ERROR_SUCCESS && rc != ERROR_FILE_NOT_FOUND) {
        err = Format(L"删除注册表项失败（%ld）", rc);
        ok = false;
    }
    std::wstring lnk = ShortcutPath();
    if (!lnk.empty() && !::DeleteFileW(lnk.c_str()) &&
        ::GetLastError() != ERROR_FILE_NOT_FOUND) {
        if (!err.empty()) err.append(L"；");
        err.append(Format(L"删除快捷方式失败（%lu）", ::GetLastError()));
        ok = false;
    }
    (void)paths;  // 清理不依赖 exe 路径，参数只为与 RegisterAumid 对称
    return ok;
}

bool ShowToasts(const std::vector<NotifyMessage>& messages, u32 expireSeconds,
                std::wstring& err) {
    err.clear();
    if (messages.empty()) return true;
    EnsureWinrtApartment();
    try {
        using namespace winrt::Windows::UI::Notifications;
        auto notifier = ToastNotificationManager::CreateToastNotifier(kAumid);
        auto expire = winrt::clock::now() +
                      std::chrono::seconds(expireSeconds ? expireSeconds : 43200);
        for (const auto& m : messages) {
            winrt::Windows::Data::Xml::Dom::XmlDocument doc;
            doc.LoadXml(BuildToastXml(m));
            ToastNotification toast(doc);
            // Tag 相同 → 同源新通知替换旧通知（需求 9.2）
            toast.Tag(m.feedId ? Format(L"f%u", m.feedId) : L"merged");
            toast.Group(L"WinMsgRSS");
            toast.ExpirationTime(expire);
            if (m.suppressPopup) toast.SuppressPopup(true);
            notifier.Show(toast);
        }
        return true;
    } catch (const winrt::hresult_error& e) {
        err = Format(L"发送通知失败：0x%08X %ls", static_cast<unsigned int>(e.code()),
                     e.message().c_str());
        return false;
    } catch (...) {
        err = L"发送通知失败（未知异常）";
        return false;
    }
}

}  // namespace wmr
