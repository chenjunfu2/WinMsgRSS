# WinMsgRSS

Windows 上的无界面 RSS/Atom 通知器：常驻后台按计划抓取订阅源，有新文章就用系统 Toast 通知你。
没有窗口、没有托盘图标，配置和查询全部通过命令行或交互式 REPL 完成。

## 特性

- 后台常驻，空闲时不占用 CPU；支持按间隔和按定点（如 `08:00`、`20:00`）抓取
- 支持 RSS 2.0 / Atom，自动处理 gzip 压缩、HTTP 重定向与常见文本编码
- 条件请求（ETag / Last-Modified）：源没更新时几乎不耗流量
- 两级合并：单个站点多篇更新、多个站点同时更新时自动合并成一条通知，避免通知轰炸
- 通知历史：被合并、被单轮上限截断的条目都能用 `history --items` 查回来，支持未读增量
- 每个源可独立设置超时、失败退避、关键字过滤、按天龄过滤、HTTP Basic 认证和自定义请求头
- 代理支持 `auto`（跟随系统）/ `manual` / `direct` 三种模式
- 单 exe、零第三方依赖，配置与历史跟着 exe 目录走，可直接放 U 盘使用

## 系统要求

- Windows 10 1809 及以上 / Windows 11（x64）
- 需要交互式桌面会话：系统 Toast 通知依赖用户会话，不能跑在 Windows 服务里

## 快速开始

下载 `WinMsgRSS.exe` 放到任意目录，然后：

```bat
:: 添加订阅源（名称可省略，默认从域名生成）
WinMsgRSS.exe add https://cubk.cn/feed.xml --name cubk

:: 查看源列表
WinMsgRSS.exe list

:: 试抓一次，不写任何文件
WinMsgRSS.exe test https://cubk.cn/feed.xml

:: 启动后台常驻（建议放进启动脚本或快捷方式，登录时运行）
WinMsgRSS.exe --run

:: 查看通知历史
WinMsgRSS.exe history --items

:: 停止后台
WinMsgRSS.exe stop
```

不带参数双击 `WinMsgRSS.exe` 会打开控制台 REPL，可以直接输入上面这些命令。

首次运行 `--run` 会自动生成默认配置并注册通知身份，不需要管理员权限。

## 常用命令

| 命令 | 说明 |
|---|---|
| `help [命令]` | 显示帮助 |
| `status` | 运行者状态、代理、各源最近结果 |
| `list` | 源列表（ID / 名称 / 启用 / 间隔 / 下次到期 / 上次结果） |
| `show <id\|名称>` | 源详情（含 ETag、已见条目数、最近批次） |
| `add <url> [选项]` | 新增源；`add` 不加参数可看完整选项 |
| `set <id\|名称> <键> <值>` | 修改单个源的配置项 |
| `set @global <键> <值>` | 修改全局配置项 |
| `remove <id\|名称>` | 删除源（历史保留） |
| `enable <id\|名称>` / `disable <id\|名称>` | 启用 / 停用源 |
| `test <url>` | 试抓一次：打印 HTTP 状态、耗时、条目数、首条标题 |
| `history [选项]` | 通知历史；`--unread` 只看未读并推进指针，`--peek` 只看不推进 |
| `stop` | 请求后台落盘并退出 |
| `exit` / `quit` | 退出 REPL |

全局选项：

| 选项 | 说明 |
|---|---|
| `--run` | 以常驻后台身份启动（不能与子命令同时使用） |
| `--loglevel <err\|warn\|info\|debug\|all>` | 只覆盖本次启动的日志级别 |
| `--dump` | 崩溃时额外生成 minidump（默认不生成） |
| `--version` / `--help` | 版本 / 帮助 |
| `--uninstall` | 清理通知身份（注册表项与开始菜单快捷方式） |

运行 `help <命令>` 可以查看每条命令的完整用法。

## 配置与数据

所有文件都在 exe 所在目录，不会写入 `%LOCALAPPDATA%`：

| 文件 | 说明 |
|---|---|
| `config.dat` / `config.bak` | 配置（订阅源、间隔、代理、过滤规则等） |
| `history.dat` / `history.bak` | 通知历史 |
| `logs/WinMsgRSS.log` | 运行日志（达到上限自动轮转） |

> 注意：`config.dat` 中保存的密码是明文，该文件等同凭据，请勿随意外发。

## 从源码构建

需要 Visual Studio 2026（或支持 C++20 的 MSVC）与 Windows SDK 10.0.26100：

```bat
msbuild WinMsgRSS.sln /p:Configuration=Release /p:Platform=x64
```

产物为 `x64\Release\WinMsgRSS.exe`。

## 许可

[MIT License](LICENSE)。

作者：[chenjunfu2](https://github.com/chenjunfu2)
