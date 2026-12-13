# WinMsgRSS 需求文档

| 项 | 值 |
|---|---|
| 文档版本 | v1.0-draft |
| 状态 | 待确认（确认后冻结为 v1.0，实现偏离必须回写本文档） |
| 目标平台 | Windows 10 1809+ / 11，x64 |
| 实现语言 | C++20，MSVC（VS 2026 / MSVC 14.51 已验证） |
| 运行时 | `/MT` 静态链接，单 exe，零第三方依赖 |

本文档是实现的唯一依据。任何与本文档不一致的实现都视为缺陷，除非先更新文档。

---

## 1. 目标与范围

### 1.1 目标

一个**无界面**的 RSS/Atom 后台通知程序：

- 常驻进程按配置定时抓取订阅源，用**系统 Toast 通知**提醒新文章；
- 只提供命令行与交互式 REPL 进行配置与查询，不提供任何窗口界面；
- 常驻时接近零开销（空闲阻塞在内核等待，无轮询、无定时器风暴）；
- 配置、运行状态、通知历史全部落盘，随 exe 目录迁移（真便携）。

### 1.2 非目标（明确不做）

- 不做托盘图标、不做主窗口、不做设置界面；
- 不做 OPML 导入导出、不做全文抓取、不做图片/附件下载；
- 不做 WebSub / PubSubHubbub 推送订阅（协议层为 pull 模式，见 §15）；
- 不自建开机自启、不写计划任务、不注册服务（由用户自己的脚本/lnk 负责拉起 `--run`）；
- 不做多语言（界面文案固定简体中文）。

### 1.3 平台约束

- 通知依赖 WinRT `Windows.UI.Notifications`，需要交互式用户会话；**不能**跑在 Session 0（服务）中。
- 抓取依赖 WinHTTP（系统代理、gzip 解压、TLS 全由系统负责）。
- 解析依赖 WinRT `Windows.Web.Syndication`。
- 全部配置为**用户级**，不需要管理员权限。

---

## 2. 术语

| 术语 | 含义 |
|---|---|
| **运行者 / run** | 唯一常驻进程，由 `--run` 启动，负责抓取、通知、写盘 |
| **客户端** | 任何非 `--run` 调用，负责配置与查询；可为一次性命令或 REPL |
| **源 / feed** | 一个订阅源（URL + 一组独立配置） |
| **批次 / batch** | 一次调度唤醒内被抓取的所有源的集合 |
| **通知批次** | 一个批次产生的全部新条目（无论最终合并成几条 Toast），是历史记录的单位 |
| **未读指针** | 历史中"上次通过 `--unread` 查看过"的位置，用于只读增量 |
| **污染源** | 解析失败、持续超时、返回非 feed 内容的源 |

---

## 3. 进程模型

### 3.1 角色

| 角色 | 触发 | 生命周期 |
|---|---|---|
| 运行者 | `--run` | 常驻，直到 `exit` / 关机 / 被杀 |
| 客户端-命令 | 任意非 `--run` 且带命令参数 | 执行一条命令后退出 |
| 客户端-REPL | 非 `--run` 且无命令参数 | 交互，直到 `exit` |

**角色由命令行决定，绝不因为"当前没有运行者"而变成运行者。**（这一点是硬约束：否则 `WinMsgRSS add ...` 会变成常驻进程卡住终端。）

### 3.2 启动判定流程

> 命名（实现补充）：互斥名为 `Local\WinMsgRSS.run.<sid-hash>`，管道名为
> `\\.\pipe\WinMsgRSS-<sid-hash>`；`<sid-hash>` 是当前用户 SID 字符串的 FNV-1a 64 十六进制。
> 这样同一会话里不同登录用户也各自独立（§13.5）。

```
解析命令行
 ├─ 有 --run
 │   └─ CreateMutexW(Local\WinMsgRSS.run, 首次创建?)
 │       ├─ ERROR_ALREADY_EXISTS → 提示"运行者已启动"(GUI 弹窗/控制台打印) → 退出码 5
 │       └─ 首次创建 → 运行者模式（§3.3）
 └─ 无 --run
     └─ OpenMutexW(Local\WinMsgRSS.run)
         ├─ 存在  → 客户端模式，连管道（重试 ≤ 2s）
         │           ├─ 连接成功 → 走管道（读配置、执行、回显）
         │           └─ 连接失败 → 提示"运行者存在但不可用" → 退出码 6
         └─ 不存在 → 客户端模式，本地文件模式（§3.4），独占打开 config/history
```

### 3.3 运行者启动序列

1. 创建 `Local\WinMsgRSS.run` 互斥（失败即已有实例）；
2. 独占打开 `config.dat`（`FILE_SHARE_NONE`）；
   - 不存在 → 生成默认配置并落盘；
   - `ERROR_SHARING_VIOLATION` → 有客户端正在写 → **不重试**，清理后提示并退出（退出码 3）；
   - CRC 校验失败 → 回退 `config.bak` → 仍失败则备份为 `config.corrupt` 并重建默认配置；
3. 读入内存后**保持句柄**，运行期间不再重新打开文件；
4. 独占打开 `history.dat`（同规则，不存在则创建空库）；
5. 创建命名管道服务端（`FILE_FLAG_FIRST_PIPE_INSTANCE`）；
6. 创建**隐藏顶层窗口**（`WS_POPUP`，`ShowWindow(SW_HIDE)`），用于接收广播消息；
   - 必须是顶层窗口：message-only 窗口收不到 `WM_POWERBROADCAST`；
7. 首次启动时注册 AUMID（§9.1）；
8. 进入主循环（§6.4）。

### 3.4 文件锁与并发

| 文件 | 运行者 | 客户端（无 run） |
|---|---|---|
| `config.dat` | 独占持有整个运行期 | 独占读改写，用完立即关闭 |
| `history.dat` | 独占持有整个运行期 | 独占只读（`--unread` 不推进指针） |

- 统一用 `CreateFileW(..., FILE_SHARE_NONE)`；后打开者直接失败，**不重试**。
- 锁的语义是"文件本身即锁"，不额外做 `.lock` 文件。
- 运行者崩溃/被结束时句柄随进程释放，不会永久锁死。

### 3.5 控制台接入判定（关键：双击也要能进 REPL）

```
1. GetStdHandle(STD_OUTPUT_HANDLE) 有效（非 NULL/INVALID，GetFileType != FILE_TYPE_UNKNOWN）
   → 直接复用（重定向到文件/管道，或启动器已经给好句柄）
2. AttachConsole(ATTACH_PARENT_PROCESS) 成功
   → 重新 CreateFileW("CONOUT$"/"CONIN$") 接管父进程的控制台（从 cmd/PowerShell 启动）
3. 两步都失败（从资源管理器 / lnk 双击）
   ├─ 客户端模式 → AllocConsole() 自建控制台窗口，进入 REPL
   │                退出前（仅此路径）等待一次按键，避免窗口一闪而过
   └─ --run 模式 → 不建任何窗口（常驻后台，日志落盘），失败时才弹 MessageBox
```

要点：

- 双击 exe 就是要**弹出控制台做配置/查询**，不是提示"请去命令行"，也不是静默退出——这是从资源管理器快速进入配置模式的正规入口。
- 只有 `--run` 这条常驻路径不允许创建窗口（否则每次开机都挂一个黑框）。
- `AllocConsole` 后必须 `SetConsoleTitleW("WinMsgRSS")`，并重开 `CONIN$`/`CONOUT$` 句柄（继承来的 std 句柄此时无效）。
- 弹窗仅用于 `--run` 失败路径（已有实例 / 配置被占用）。弹窗前必须确保已释放所有文件句柄、管道、互斥量，统一走 `ShutdownAndReport()`。
- 正常命令输出永远走控制台；不要用 MessageBox 打断脚本。

### 3.6 退出码

| 码 | 含义 |
|---|---|
| 0 | 成功 |
| 1 | 通用失败 |
| 2 | 命令行参数错误 |
| 3 | 配置/历史文件被占用 |
| 4 | 配置损坏且无法恢复 |
| 5 | 运行者已存在 |
| 6 | 运行者存在但管道不可用 |
| 7 | 管道协议错误 |

### 3.7 命名管道协议

管道名 `\\.\pipe\WinMsgRSS-<sid-hash>`，**消息模式**、双向、单实例（同一时刻只服务一个客户端）。

**设计原则：客户端不解析配置，也不渲染数据——它把命令行原样发给运行者，运行者用同一套命令处理器执行并把格式化好的文本回传。** 这样"本地文件模式"与"管道模式"共用同一份实现，只替换存储后端。

帧头（24 字节）+ payload（UTF-16LE）：

```
u32 magic   = 'WIPC' (0x43495057)
u16 version = 1
u16 op      // 1=PING 2=EXEC 3=STOP
u32 status  // 请求帧填 0；响应帧为结果码（0=成功）
u32 len     // payload 字节数，单帧上限 64 KB
u32 seq     // 请求序号，响应原样回显
u32 flags   // bit0 = more（响应分片，还有后续帧）
```

- `EXEC` 的 payload 是**原始命令行文本**（例如 `add https://cubk.cn/feed.xml --name cubk`），不含 exe 名；
- 响应 payload 是已渲染好的文本（表格、提示、错误信息），客户端直接 `WriteConsoleW`/写重定向句柄；
- 大输出（`history --items`）按 `flags.more` 分片，客户端循环读取直到 `more=0`；
- 请求超时 30 秒（`history` 给 60 秒），超时断开并提示；
- 管道忙（已有客户端连接）→ 第二个客户端立即失败并提示"另一个客户端正在使用"；
- 运行者的连接处理放在独立线程，**不阻塞调度主循环**；`test` 这类耗时命令在线程内完成后再回帧；
- `STOP`（op=3，无 payload）：运行者收到后立即落盘（config + history）、关闭管道与全部句柄、正常退出。客户端等 run 释放互斥（≤5 秒）后回显"已停止"，超时则提示"停止超时"。

REPL 在启动时探测一次角色并绑定；之后每条命令前用 `WaitForSingleObject(runMutex, 0)` 快速复核，若运行者中途出现/消失则自动切换本地/管道模式并提示。

---

## 4. 文件与格式

### 4.1 文件清单（全部位于 **exe 所在目录**）

> 注意：是 exe 所在目录（`GetModuleFileNameW` 取父目录），**不是**当前工作目录。这是硬要求。

| 文件 | 说明 |
|---|---|
| `WinMsgRSS.exe` | 主程序 |
| `config.dat` | 配置 + 运行状态（二进制，见 §4.2） |
| `config.bak` | 上一次成功写入的备份 |
| `history.dat` | 通知历史（二进制，见 §4.3） |
| `history.bak` | 历史备份 |
| `logs/WinMsgRSS.log` | 运行者日志（§11） |
| `logs/WinMsgRSS.log.1..N` | 轮转日志 |

日志目录：`logs/`（不存在则创建）。查询模式不写任何日志文件。

### 4.2 `config.dat` v1 布局

小端序，所有字符串为 `u32 字节长度 + UTF-16LE 数据`（长度不含自身）。

```
Header (24B)
  u32  magic        = 'WMRS'  (0x53524D57)
  u16  version      = 1
  u16  flags        = 0        // bit0: 含 HIST 段（保留位）
  u32  total_size
  u32  crc32        // 覆盖 header 之后全部字节
  u32  section_count
  u32  reserved

Section[]  (每段 12B 头 + 负载)
  u32  type         // 1=CONF 2=STAT 3=HIST
  u32  size
  u32  crc32
  u8[] payload
```

**CONF 段（type=1）**

```
// 全局
u32  global_interval_sec
u8   jitter_percent
u32  retry_backoff_max_sec
u32  max_response_bytes
u32  max_items_scan
u32  max_new_per_poll
u32  merge_per_feed_max
u32  merge_global_max
u32  slow_timeout_ms
u32  serial_max_sources
u32  parallel_workers
u8   proxy_mode          // 0=auto 1=manual 2=direct
str  proxy_url
str  proxy_bypass
str  user_agent
u8   quiet_policy        // 0=suppress 1=drop 2=always（预留，见 §9.4）
u8   first_run_seed      // 1=首次订阅不推历史
u8   catchup_on_start
u32  log_max_bytes
u8   log_max_files
u32  daily_count
str  daily_times[]

// 源列表
u32  feed_count
feed[]:
  u32  id                // 自增，不复用
  str  name              // 唯一，命令里可代替 id
  str  url
  u8   enabled
  u8   follow_global     // 1=interval 与 daily 都跟随全局
  u32  interval_sec      // follow_global=0 时有效
  u32  daily_count
  str  daily_times[]     // "HH:MM"
  u32  timeout_ms        // 0=用内置默认
  u32  max_items_scan    // 0=继承全局
  u32  max_new_per_poll  // 0=继承全局
  u32  max_age_days      // 0=不限
  str  title_prefix
  u8   silent
  u8   quiet_policy      // 255=继承全局
  str  keyword_include
  str  keyword_exclude
  u8   auth_type         // 0=none 1=basic
  str  auth_user
  str  auth_pass
  u16  header_count
  (str,str)[] headers
```

> **v1 段尾扩展字段**（实现补充，遵守 §4.5 的"新增字段一律追加到段尾"）：
> CONF 段尾部依次追加 `u8 log_level`（0=err/1=warn/2=info/3=debug，对应 §5.1 的 `log_level`）、
> `u8 show_summary`、`u32 notify_expire_sec`、`u32 seen_limit`、`u32 fail_warn_threshold`、
> `u32 next_feed_id`。旧版本读取时忽略尾部多余字节；本实现读取时按剩余字节逐个探测，缺省则用默认值。
> 依据：§5.1 要求持久化 `log_level`，§8.3/§9.2/§13.1 的三项也需要持久化，但原布局未列出。

**STAT 段（type=2）**

```
u32  feed_stat_count
feed_stat[]:
  u32  feed_id
  u64  last_check_ft        // FILETIME，UTC
  u64  last_success_ft
  u32  fail_count
  str  etag
  str  last_modified
  u32  seen_count
  u64  seen_hash[]          // FNV-1a 64，保留最近 N 个
```

**HIST 段（type=3）**：见 §4.3（同一份结构，独立文件时复用）。

### 4.3 `history.dat` v1 布局

独立文件，结构与 `config.dat` 相同的 Header + 单个 HIST 段：

```
u64  next_batch_id
u64  unread_batch_id      // 未读指针：该 id 及之后为未读
u32  batch_count
batch[]:                  // 按时间升序，超过上限从最旧开始丢
  u64  batch_id
  u64  time_ft            // 批次产生时间
  u32  toast_count        // 本批次实际发出的 Toast 条数
  u32  item_count
  item[]:
    u32  feed_id
    str  feed_name        // 冗余存，源被删后历史仍可读
    str  title
    str  link
    str  guid
```

保留策略：`min(200 批, 7 天)`，超出从最旧丢弃；`unread_batch_id` 超出范围时收敛到最旧。

> 批次语义（实现补充）：一个 batch 是**一次调度唤醒内全部源**产生的新条目集合（可跨多个源），
> 与 §2 对"通知批次"的定义一致；`toast_count` 是该批次实际发出的 Toast 条数。
> `history --feed` 过滤时按 batch 内条目筛源。

### 4.4 原子性与损坏恢复

- **不采用** `tmp + ReplaceFile`：运行者独占持有句柄时 `ReplaceFile` 需要 `FILE_SHARE_DELETE`，不可行。
- 写策略：`SetFilePointer(0)` → 写全量（Header 中 `total_size` 随后回填）→ `SetEndOfFile` → `FlushFileBuffers`。
- 写之前先把当前内容整份复制为 `.bak`（同一句柄 `ReadFile` + 新句柄写）。
- 启动校验：`crc32` 不匹配 → 回退 `.bak` → 仍失败 → 原文件改名为 `.corrupt-<时间戳>`，重建默认。**绝不静默丢数据**。
- 写入节流：批次结束后若有变更则写一次；崩溃最多丢失一个批次的状态（表现为下次多抓一轮，无害）。

### 4.5 兼容策略

- `version > 当前` → 拒绝启动，提示"配置由更新版本创建"。
- `version < 当前` → 走迁移函数，迁移前自动备份为 `config.v<n>.bak`。
- 新增字段一律追加到段尾并以 0 填充，旧版本读取时忽略尾部多余字节。

---

## 5. 配置参考

### 5.1 全局项

| 键 | 类型 | 默认 | 说明 |
|---|---|---|---|
| `global_interval_sec` | u32 | 600 | 全局抓取间隔（秒），最小 30 |
| `jitter_percent` | u8 | 15 | 抖动百分比，避免同时打同一域名 |
| `retry_backoff_max_sec` | u32 | 3600 | 失败退避上限 |
| `max_response_bytes` | u32 | 2097152 | 单次响应字节上限（解压后累计，超过中止） |
| `max_items_scan` | u32 | 50 | 只解析 feed 前 N 条 |
| `max_new_per_poll` | u32 | 5 | 单源单轮最多通知 N 条 |
| `merge_per_feed_max` | u32 | 3 | 站点内合并阈值（>N 合并成 1 条） |
| `merge_global_max` | u32 | 6 | 全局合并阈值（>N 合并成 1 条） |
| `slow_timeout_ms` | u32 | 5000 | 超过此时长视为"慢源"，单开线程 |
| `serial_max_sources` | u32 | 30 | 源数 ≤ 此值时串行，超出走线程池 |
| `parallel_workers` | u32 | 4 | 线程池大小 |
| `proxy_mode` | enum | auto | auto/manual/direct |
| `proxy_url` | str | 空 | manual 模式，如 `http://127.0.0.1:7897` |
| `proxy_bypass` | str | 空 | 仅 manual 模式 |
| `user_agent` | str | `WinMsgRSS/1.0` | 全局默认 UA |
| `quiet_policy` | enum | suppress | 预留（§9.4） |
| `first_run_seed` | u8 | 1 | 首次订阅只记 ID 不通知 |
| `catchup_on_start` | u8 | 1 | 启动立即抓一轮 |
| `log_level` | enum | info | 日志阈值；REPL `set @global log_level` 可热改并持久化 |
| `log_max_bytes` | u32 | 1048576 | 单个日志上限 |
| `log_max_files` | u8 | 4 | 保留轮转份数 |
| `daily_times` | str[] | 空 | 全局定点，如 `08:00,20:00`（本地时间） |

### 5.2 每源项

| 键 | 默认 | 说明 |
|---|---|---|
| `name` | 必填 | 唯一，命令中可代替 id |
| `url` | 必填 | RSS/Atom URL |
| `enabled` | 1 | |
| `follow_global` | 1 | 1=间隔与定点都跟随全局 |
| `interval_sec` | 0（跟随） | 0=跟随全局；>0 用自身值 |
| `daily_times` | 空 | 自身定点，空=跟随全局 |
| `timeout_ms` | 15000 | **每源独立**，不做全局超时 |
| `max_items_scan` | 0（继承） | |
| `max_new_per_poll` | 0（继承） | |
| `max_age_days` | 0（不限） | 只通知 N 天内发布的条目 |
| `title_prefix` | 空 | 通知标题前缀 |
| `silent` | 0 | 只入库不通知 |
| `quiet_policy` | 继承 | |
| `keyword_include` / `keyword_exclude` | 空 | 子串匹配，命中 exclude 直接静默入库 |
| `auth_type` / `auth_user` / `auth_pass` | none | HTTP Basic（明文存储，见 §13.4） |
| `headers` | 空 | 自定义请求头，如 `Referer: …` |

### 5.3 派生规则

- `interval_sec = 0 && follow_global` → 用 `global_interval_sec`；
- `daily_times` 为空 && `follow_global` → 用全局 `daily_times`；
- 二者可**同时生效**：下次触发 = `min(上次触发 + interval, 下一个未过的定点)`。

---

## 6. 调度

### 6.1 触发条件

对每个源维护 `next_due`：

```
next_due = min(
     last_trigger + jitter(interval_sec),
     下一个 daily 点（本地时间，严格大于 last_trigger）
)
```

- 抖动：`interval_sec * (1 ± jitter_percent%)`，对每源固定随机种子（避免每轮抖动导致拥塞）；
- 失败退避：`interval_sec` 连乘 2，封顶 `retry_backoff_max_sec`；一次成功立即复位；
- 定时点触发后，`last_trigger = now`，同一分钟内不重复触发；
- 所有源 `next_due` 的最小值即"下一次全局唤醒时刻"。

### 6.2 系统事件

| 事件 | 处理 |
|---|---|
| `WM_POWERBROADCAST` + `PBT_APMRESUMEAUTOMATIC` | 立即触发一轮（走 `catchup` 逻辑），并重算全部 `next_due` |
| `WM_TIMECHANGE` | 重算全部 `next_due`（定点依赖墙钟） |
| `WM_QUERYENDSESSION` | 返回 TRUE，落盘后准备退出 |
| `WM_ENDSESSION` | 落盘，关闭句柄，退出 |

### 6.3 实现

- 单个 `CreateWaitableTimerExW(NULL, NULL, 0, ...)`（**不使用** `CREATE_WAITABLE_TIMER_HIGH_RESOLUTION`：高精度定时器会阻止系统进入深度睡眠，对分钟级调度有害）；
- 主循环 `MsgWaitForMultipleObjectsEx({hTimer, hStop, hPipeConn}, 下一个 next_due, QS_ALLINPUT, MWMO_ALERTABLE)`，同时兼顾窗口消息；
- 任何配置变更/事件后重算并重设定时器；
- 空闲时线程完全阻塞在内核，0 CPU、无轮询。

---

## 7. 抓取管线

### 7.1 WinHTTP 会话

- **每个批次新建一次 `WinHttpOpen`**（`WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY`），批次结束后关闭。
  理由：`AUTOMATIC_PROXY` 只在 `WinHttpOpen` 时读取系统代理，批次级重建可让用户中途开关代理软件立即生效，开销约 1ms。
- 每请求独立 `WinHttpOpenRequest` → `WinHttpSendRequest` → `WinHttpReceiveResponse` → 读取循环 → 关闭。
- URL 解析用 `WinHttpCrackUrl`（`dwFlags=0`）：实测本机 SDK 的该 API 传 `ICU_ESCAPE` 会直接返回 87，
  因此路径由程序自行做 UTF-8 百分号编码（保留已存在的 `%`，避免二次编码）。

### 7.2 条件请求

- 首次请求不带条件头；
- 之后带 `If-None-Match: <etag>`（若已知）与 `If-Modified-Since: <last_modified>`（若已知）；
- 响应 `304` → 只更新 `last_check_ft`，不解析、不通知；
- 响应 `200` → 记录响应头中的 `ETag` / `Last-Modified` 到 STAT。

### 7.3 代理

| 模式 | 实现 |
|---|---|
| `auto` | `WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY`（读取系统/IE 代理设置，含 PAC） |
| `manual` | `WINHTTP_OPTION_PROXY` + `WINHTTP_ACCESS_TYPE_NAMED_PROXY` |
| `direct` | `WINHTTP_ACCESS_TYPE_NO_PROXY` |

- `status` 命令通过 `WinHttpGetIEProxyConfigForCurrentUser` 展示"当前系统代理"（仅展示，不强制设置）。
- 注意：WinHTTP **不读** `HTTP_PROXY` 环境变量，只认系统代理配置。

### 7.4 解压与限额

- 设置 `WINHTTP_OPTION_DECOMPRESSION = WINHTTP_DECOMPRESSION_FLAG_GZIP | DEFLATE`；
- **不要**再手动添加 `Accept-Encoding`（WinHTTP 会自行设置并覆盖）；
- **不要**依赖 `Content-Length`（WinHTTP 解压后会剥掉它）；
- 限额靠读取循环累计（解压后字节数），超过 `max_response_bytes` 立即 `WinHttpCloseHandle` 中止并记为失败。

### 7.5 必设项（历史坑，代码旁需加注释）

1. **重定向**：WinHTTP 默认**不跟随** 30x（5.1 起安全默认），必须 `WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS`，否则 `feed.xml` → `feed.xml/` 直接失败。
2. **解压**：开启 `WINHTTP_OPTION_DECOMPRESSION` 后 WinHTTP 自动加 `Accept-Encoding` 并剥离 `Content-Length`，因此限额只能靠字节计数。
3. **超时**：`WinHttpSetTimeouts(hRequest, resolve, connect, send, receive)`，**在 request 句柄上设**，实现每源独立超时。注意它约束的是**单次 socket 操作**而不是整体耗时，因此源的 `timeout_ms` 必须在读取循环里作为**整体 deadline** 判定（`GetTickCount64() - start > timeout_ms` 即中止），否则分块接收时会远远超出配置值。**此处实现必须写注释说明这个坑**（否则后人一定会把它当成总超时）。
4. **认证**：`auth_type=basic` 时 `WinHttpSetCredentials(WINHTTP_AUTH_TARGET_SERVER, WINHTTP_AUTH_SCHEME_BASIC, ...)`。

### 7.6 并发策略

```
if 源数 <= serial_max_sources:
    基线并发 = 1（串行）
else:
    基线并发 = parallel_workers

每个源的 timeout_ms > slow_timeout_ms  → 直接投递到线程池（不占串行队列）
其余源                                → 串行队列依次处理
```

- 批次语义：本批次全部任务完成（或各自超时）后，汇总结果统一进通知阶段；
- 线程数上限 = `parallel_workers`，串行队列占 1 个名额。

---

## 8. 解析与去重

### 8.1 编码嗅探

`SyndicationFeed::Load` 接收宽字符串，因此必须先转码：

1. 有 BOM（UTF-8/UTF-16LE/BE）→ 按 BOM；
2. 否则读前 512 字节，找 `<?xml ... encoding="xxx"?>` → 用该 codepage；
3. 都没找到 → 先按 UTF-8 严格解码，失败再按系统 ANSI codepage（GBK）；
4. 转成 UTF-16 后 `SyndicationFeed::Load`。

### 8.2 条目映射

| 字段 | 来源 |
|---|---|
| title | `Item.Title().Text()`，空则 `(无标题)` |
| id / guid | `Item.Id()`，空则回退 `ItemUri`，再回退 `FNV1a64(title + published)` |
| link | `Item.ItemUri()`（可能为空），空则从 `Item.Links()` 取第一个 `rel=alternate` |
| published | `Item.PublishedDate()`；为 0 时用 `LastUpdatedTime()`；仍为 0 用当前时间 |
| summary | `Item.Summary().Text()`，去 HTML 标签后截断到 300 字符 |

- 时间统一用 `winrt::clock::to_sys()` 转 UTC epoch，**不做本地时区运算**（历史上 Python 版在此处有 -8h bug）。
- `ItemUri()` 在某些源上恒为空（已实测），因此链接必须同时尝试 `Links()`。

### 8.3 去重

- 键 = `FNV1a64(guid)`，每源保留最近 `seen_limit`（默认 500）个；
- 首轮（该源 `first_run_seed=1` 且无既有 seen）→ 只记录、不通知；
- 新条目判定失败即视为"新"，宁可重复不丢。

### 8.4 过滤

按顺序：`enabled` → `max_age_days` → `keyword_exclude` → `keyword_include` → `max_items_scan` 截断。
命中 exclude 或超出 `max_items_scan` → 静默入库（记入 history 但不通知？**否**：直接丢弃，不入 history）。

---

## 9. 通知

### 9.1 AUMID 注册（自动，幂等）

运行者启动时检查，缺失则自动创建：

1. `HKCU\Software\Classes\AppUserModelId\WinMsgRSS`：
   - `DisplayName` = `WinMsgRSS`
   - `IconUri` = `<exe 路径>`
2. 开始菜单快捷方式 `%APPDATA%\Microsoft\Windows\Start Menu\Programs\WinMsgRSS.lnk`，通过 `IShellLink` + `IPropertyStore` 写入 `PKEY_AppUserModel_ID = WinMsgRSS`；
3. 快捷方式已存在但指向的 exe 路径不匹配（程序被移动）→ 重建。

- 全部用户级，免管理员；
- `--uninstall` 时清理上述两项。

### 9.2 单条通知

模板：`ToastText02`（标题行 + 正文行）

| 元素 | 内容 |
|---|---|
| 标题行 | `item.title`（过长截断） |
| 正文行 | `feed.name` +（`show_summary` 时追加 ` · ` + 摘要 60 字） |
| 点击 | `activationType="protocol"`，`arguments=<link>`，由 shell 调默认浏览器 |
| 声音 | 默认开；`silent` 源或全局静音时 `<audio silent="true"/>` |
| 过期 | `ExpirationTime` = 12 小时（可配），避免通知中心堆积 |
| 标识 | `Tag = "f<feed_id>"`，`Group = "WinMsgRSS"` → 同源新通知替换旧通知 |

> silent 语义（实现补充）：`silent=1` 的源按 §5.2 的"只入库不通知"处理，**不生成 Toast**；
> `<audio silent="true"/>` 与 `SuppressPopup(true)` 用于 `quiet_policy=suppress`（§9.4）。
> 合并通知的 Tag 固定为 `merged`。

### 9.3 合并规则

批次内先收集全部新条目，再按两级上限合并：

```
1) 站点内：若某源新条目数 > merge_per_feed_max
     → 该源所有条目合并为 1 条：
       标题 = "<源名>：<N> 条更新"
       正文 = "<标题1> · <标题2> · …"（最多列 5 个，超出省略）
       点击 = 无 action（用户改用 history 查看）

2) 全局：若合并后待发 Toast 总数 > merge_global_max
     → 全部合并为 1 条：
       标题 = "WinMsgRSS：<M> 个源更新"
       正文 = "<源A> 3 条 / <源B> 5 条 / …"
       点击 = 无 action

3) 单条上限：每源未超阈值时，最多发 max_new_per_poll 条，超出部分只入 history
```

- 两个阈值独立配置、独立生效；
- 合并通知正文允许被 Windows 截断（用户明确接受，靠 `history` 弥补）；
- **所有**新条目（含被合并、被 `max_new_per_poll` 截断的）都写入历史，保证不丢信息。

### 9.4 静默策略（本期预留，不实现检测）

- 本期仅实现 `quiet_policy` 配置位与写入路径，**不做**全屏/游戏检测（用户决定先依赖系统行为）；
- 预留实现位：`suppress` = `ToastNotification.SuppressPopup(true)`（进通知中心不弹横幅）、`drop` = 只入库、`always` = 照发；
- 后续可加 `SHQueryUserNotificationState` + 前台窗口几何 + 进程名黑名单，届时只改 `QuietPolicy` 模块。

### 9.5 历史写入

- 每个批次写入一条 batch（含全部条目，不论是否被合并）；
- batch 数超过上限时丢最旧的，并同步推进 `unread_batch_id`。

---

## 10. 命令行参考

### 10.1 全局选项

| 选项 | 适用 | 说明 |
|---|---|---|
| `--run` | 启动运行者 | 与任何子命令互斥 |
| `--loglevel <err\|warn\|info\|debug\|all>` | 仅 `--run` | 覆盖**本次启动**的日志阈值，不写回配置；持久值见配置 `log_level`（§11.1） |
| `--dump` | 仅 `--run` | 崩溃时生成 minidump（默认不生成） |
| `--uninstall` | 任意 | 清理 §9.1 的 AUMID 注册表项与开始菜单快捷方式（用户级，免管理员） |
| `--help` / `-h` | 任意 | 帮助 |
| `--version` | 任意 | 版本 |

### 10.2 子命令

| 命令 | 说明 |
|---|---|
| `help [cmd]` | 帮助 |
| `status` | 运行者状态：PID、启动时间、代理、源数、下次唤醒、各源上次成功/失败/连续失败 |
| `list` | 源列表：`id 名称 启用 间隔 下次到期 上次结果` |
| `show <id\|name>` | 单源详情（含 ETag、seen 数、最近错误、最近批次） |
| `add <url> [选项]` | 新增源；选项见 §10.3 |
| `set <id\|name> <key> <value>` | 修改单源配置项 |
| `set @global <key> <value>` | 修改全局配置项 |
| `remove <id\|name>` | 删除源（同时清理其 STAT 与历史？**否**：历史保留，STAT 删除） |
| `enable <id\|name>` / `disable <id\|name>` | 启停 |
| `test <url>` | 试抓一次：不写入任何文件，打印 HTTP 状态、耗时、条目数、首条标题 |
| `stop` | 请求运行者落盘并优雅退出（走 IPC `OP_STOP`）；无运行者时提示"当前无运行实例" |
| `history [选项]` | 通知历史，见 §10.4 |
| `exit` / `quit` | 退出 REPL / 结束客户端 |

### 10.3 `add` 选项

```
add <url>
  [--name <名称>]
  [--interval <秒>]           0 或省略 = 跟随全局
  [--daily HH:MM,HH:MM]
  [--timeout <毫秒>]
  [--prefix <标题前缀>]
  [--silent]
  [--max-items <N>]
  [--max-new <N>]
  [--max-age <天数>]
  [--include <关键词>] [--exclude <关键词>]
  [--auth <user:pass>]
  [--header "K: V"] ...       可重复
  [--disabled]
```

- 名称缺省时自动从 host 生成（`cubk.cn`），重名自动追加 `-2`；
- `add` 成功后：有运行者 → 立即生效，并在**当前配置进程**内输出"N 条历史已记录（首抓只记 ID，不通知）"；
- 冷添加（无运行者）→ 只写文件，输出"配置已保存，暂未获取历史（运行者启动后首次抓取会记录基线）"，**不假装抓过**。

### 10.4 `history` 选项

```
history                  最近 20 个批次（普通查询，**不改变未读标记**）
history --limit <N>      指定批次数
history --feed <id|name> 只看某源
history --last           只看最近一批（即"刚才通知的"）
history --items          展开条目明细（默认按批次汇总）
history --unread         只看未读批次，**并推进未读指针**（消费式）
history --unread --peek  只看未读批次，**不推进指针**（`--peek` 仅允许与 `--unread` 同用，单独使用报参数错误）
```

输出为表格，列宽按**显示宽度**计算（全角字符记 2 列），否则中文必然错位：

```
时间              源        条数  标题
2026-12-13 14:02  cubk       3    （批次 #12，共 3 条，已合并）
                    └ <文章标题 1>  <链接>
                    └ <文章标题 2>  <链接>
```

- 无运行者时：打印"当前无运行实例，直接读取历史文件"，`--unread` 不推进指针；
- 时间一律本地时区 `YYYY-MM-DD HH:MM:SS`。

### 10.5 REPL 行为

- 提示符 `> `，`help` 列出命令，`exit`/`quit`/EOF 退出；
- 支持命令历史（↑/↓，进程内，不落盘）；
- 运行者中途退出 → 提示"运行者已退出，切换到本地文件模式"，继续可用；
- 无运行者启动 → 提示"当前无运行实例（本地文件模式）"；
- 输入错误 → 打印错误 + 该命令用法，不退出。

---

## 11. 日志

### 11.1 级别（阈值语义，已定稿）

采用业界通用的**阈值（severity threshold）语义**——与 syslog、log4j、Python `logging`、spdlog 一致：指定一个级别，记录"该级别及更严重"的全部日志。

| 取值 | 实际记录 |
|---|---|
| `err` | 仅 err |
| `warn` | err + warn |
| `info` | err + warn + info（**默认**） |
| `debug` | err + warn + info + debug |
| `all` | `debug` 的别名（等价写法） |

- 级别是包含关系，**不支持 `+` 拼接**；出现 `+` 按参数错误处理并打印用法（`--loglevel err|warn|info|debug|all`）；
- 生效来源：配置项 `log_level`（持久值）+ 启动参数 `--loglevel`（**仅覆盖本次启动**，不写回配置）；
- 运行中执行 `set @global log_level <x>` → **立即生效并持久化**，且此后 `--loglevel` 不再影响本次进程；
- 仅 `--run` 读写该配置项；查询模式不写日志、也不修改它。

### 11.2 格式与轮转

- 路径：`<exe 目录>\logs\WinMsgRSS.log`；
- 行格式：`2026-12-13 14:02:33.123 [info ] [feed:cubk] message`；
- 达到 `log_max_bytes`（默认 1 MB）时轮转：`log.N` 删除 → `log.N-1`→`log.N` → … → `log`→`log.1` → 新建 `log`；保留 `log_max_files`（默认 4）份；
- 日志内容要求：**打清楚但不啰嗦**——每次批次一行摘要（源数、耗时、新条目数、错误数）、每次请求失败一行（源、HTTP 状态或错误码）、配置变更一行。`debug` 才输出逐请求细节。

### 11.3 崩溃

- 默认：`SetUnhandledExceptionFilter` 中用裸 `WriteFile` 写一行（异常码 + 地址）后退出，**不分配内存、不做格式化**（崩溃处理器里堆不可信）；
- 指定 `--dump` 时额外生成 `logs\crash-<时间戳>.dmp`（`MiniDumpWriteDump`，`dbghelp.lib`）；
- 不做自动重启（由用户的启动方式决定）。

---

## 12. 构建

### 12.1 目录结构

```
WinMsgRSS/
  WinMsgRSS.sln
  WinMsgRSS.vcxproj (+ .filters)
  props/
    Common.props            ← 由 BasicConfiguration.props 拷贝改写
    Dependencies.props      ← 由 LibraryDependencies.props 拷贝改写（无项目依赖）
  src/
    main.cpp         入口、命令行解析、角色分派
    App.cpp/.h       运行者主循环、生命周期
    Ipc.cpp/.h       命名管道、协议编解码
    Config.cpp/.h    config.dat 读写、增删改查、默认值
    History.cpp/.h   history.dat 读写、撤回、未读指针
    Commands.cpp/.h  命令解析与执行（本地文件模式与管道模式共用同一份实现）
    Scheduler.cpp/.h next_due 计算、抖动、退避
    Fetch.cpp/.h     WinHTTP 封装、条件请求、代理、限额
    Parse.cpp/.h     编码嗅探、SyndicationFeed 映射
    Notify.cpp/.h    AUMID 注册、Toast 模板、合并
    Console.cpp/.h   控制台附着、REPL、表格渲染、宽度计算
    Log.cpp/.h       日志、轮转、崩溃处理
    Paths.cpp/.h     exe 目录、文件路径
    Util.cpp/.h      字符串、FNV1a64、时间、CRC32
  res/
    WinMsgRSS.rc     版本信息、图标、manifest
    WinMsgRSS.ico
  docs/
    requirements.md  本文件
```

### 12.2 关键设置

| 项 | 值 | 原因 |
|---|---|---|
| 语言标准 | `/std:c++20` | MSVC 14.51 移除 `<experimental/coroutine>`，C++/WinRT 在 C++17 下编译失败 |
| 异常 | `/EHsc` | C++/WinRT 依赖异常 |
| 运行库 | `/MT` | 单 exe 无 CRT 依赖 |
| 字符集 | Unicode | 全程 `W` API |
| 子系统 | `WINDOWS` | 双击不弹黑框，靠 `AttachConsole` 接入父控制台 |
| 一致性 | `/Zc:__cplusplus` | 避免 `__cplusplus` 误报 |
| 链接库 | `winhttp.lib shlwapi.lib shell32.lib ole32.lib windowsapp.lib dbghelp.lib` | 全系统库 |
| SDL 检查 | 关闭（沿用你的 props） | |

### 12.3 依赖

- 无第三方源码、无 `deps/` 目录、无 NuGet 包；
- 不拷贝 `NBT_CPP` 的 zlib / xxhash / `NBT_IO.hpp`（已确认：解压交给 WinHTTP）。

---

## 13. 错误处理与边界

### 13.1 单源失败不影响其他源

- 超时 / DNS 失败 / 非 200 / 解析失败 → 记 `fail_count`，按 §6.1 退避；
- `fail_count` 达到阈值（默认 10）→ 日志 warn，但不自动禁用（避免误伤临时故障）。

### 13.2 非 feed 内容

- `Content-Type` 不是 XML 或 `SyndicationFeed::Load` 抛异常 → 记失败，日志记录前 200 字节便于排查。

### 13.3 超大/畸形容器

- 响应超限 → 中止（§7.4）；
- 条目数超 `max_items_scan` → 截断；
- 标题/摘要超长 → 截断（通知 120 字，历史存全文但单字段上限 4096）。

### 13.4 明文密码

- `auth_pass`、`proxy` 凭据**明文**存储在 `config.dat`；
- `help` 与文档中明确提示：该文件等同凭据，勿随意外发。

### 13.5 多用户

- 互斥/管道名带用户 SID 哈希（`WinMsgRSS-<sid-hash>`），每个登录用户独立运行一份；
- 配置与历史各自在各自 exe 目录（同一份便携拷贝被多用户共用时，由文件锁自然串行）。

---

## 14. 验收清单

### 14.1 功能

- [ ] `--run` 启动后空闲 CPU ≈ 0%，无轮询、无定时器风暴；
- [ ] 首次 `--run` 自动生成默认配置与 AUMID，通知可正常弹出；
- [ ] 条件请求生效：源未更新时服务端返回 304，日志记录且不产生通知；
- [ ] 每源独立超时生效（慢源不阻塞快源）；
- [ ] 站点内与全局两级合并均按阈值生效，合并通知点击无动作；
- [ ] 合并掉的条目可在 `history` 中完整查到（含标题与链接）；
- [ ] `add/set/remove/enable/disable/test/list/show/status` 在两种模式下（有 run/无 run）行为一致；
- [ ] 运行者在跑时，客户端**绝不**直接读配置（走管道）；
- [ ] 运行者不在时，客户端独占锁文件，并发第二个客户端立即失败并提示；
- [ ] 系统休眠唤醒后立即补抓；
- [ ] 系统时间被修改后定点重算正确。

### 14.2 持久化

- [ ] 强杀运行者后重启，配置与历史不丢；
- [ ] 手动损坏 `config.dat` 的 CRC → 启动自动回退 `.bak`；
- [ ] `config.dat` 被外部程序打开（模拟占用）→ `--run` 立即失败并提示，不重试。

### 14.3 体验

- [ ] 中文表格列对齐正确（全角字符宽度）；
- [ ] 双击 exe 无参数 → 弹出控制台进入配置/查询 REPL（§3.5 / §16.1，退出前等一次按键）；`--run` 绝不建窗口
- [ ] 从 cmd 启动 → 无黑框闪烁，输出正常；
- [ ] `history` 输出可重定向到文件（自动 UTF-8）。

---

## 15. 后续（不在本期）

1. **WebSub 推送**：需要源声明 `<link rel="hub">`，本地起 HTTP 回调端点；当前实测目标源不支持，优先级低。
2. **游戏/全屏静默**：`SHQueryUserNotificationState` + 前台窗口几何 + 进程黑名单，接入 §9.4 的 `quiet_policy`。
3. **私有源扩展**：Cookie 会话、OAuth（Miniflux/Feedly）。
4. **OPML 导入导出**。
5. **多语言**。

---

## 16. 决策记录

### 16.1 已确认

| 项 | 结论 |
|---|---|
| 角色划分 | 由命令行决定；`--run` 常驻，其余一律客户端 |
| 双击无参数 | `AllocConsole()` 自建控制台并进入配置/查询 REPL；退出前等一次按键 |
| `--run` 双击/lnk | 不建任何窗口；失败才弹 MessageBox |
| 文件锁 | `FILE_SHARE_NONE`，后到者立即失败不重试；无 run 时读改写 |
| 管道协议 | 转发原始命令行文本，run 执行后回传已渲染文本 |
| `history` | 普通查询不改未读标记；`--unread` 消费并推进；`--peek` 仅作 `--unread` 的修饰 |
| 新增源首抓 | 有 run：输出"N 条历史已记录"；冷添加：输出"暂未获取历史" |
| `stop` 命令 | 客户端发 `OP_STOP`，run 落盘后优雅退出 |
| 并发 | 源数 ≤ 30 串行；慢源（>`slow_timeout_ms`）独立进池；线程数可配 |
| 每源超时 | 独立配置，且以"整体 deadline"实现（见 §7.5） |
| `remove` 后 | 历史保留（冗余存源名），STAT 删除 |
| 间隔 | 默认 600s，最小 30s；间隔与定点可并存取最近 |
| 合并 | 两级阈值独立生效，合并通知点击无动作，条目全量进历史 |
| 通知正文 | 源名（+可选摘要 60 字，默认关） |
| `--dump` / `--loglevel` | 仅 `--run` 有效 |
| 崩溃 | 默认只写一行日志；`--dump` 才生成 minidump |
| 图标 | 暂用系统默认 |
| 日志级别 | 阈值语义：`err`<`warn`<`info`<`debug`，`all`=`debug` 别名，默认 `info`，不支持 `+` |
| 日志级别来源 | 配置 `log_level`（持久）+ `--loglevel`（仅本次启动覆盖）；`set @global log_level` 热改并持久化 |
| 依赖 | 无第三方；解压、代理、TLS 全交系统 |

### 16.2 待确认

无。所有决策已定稿，可以开始实现。

---

## 17. 实现说明与偏差记录

> 本节记录实现阶段发现"文档自相矛盾 / 无法按原文落地 / 需要补充"的点，均已反映到正文。
> 代码中对应位置都有 `// 为什么` 注释；改动全部是补充，没有删减既有需求。

| # | 位置 | 原文/缺口 | 实现处理 |
|---|---|---|---|
| 1 | §3.2 | 互斥名只写 `Local\WinMsgRSS.run`，与 §13.5"名字带 SID 哈希"冲突 | 互斥与管道名都加 `<sid-hash>` 后缀（SID 字符串的 FNV-1a 64） |
| 2 | §4.2 | CONF 段缺 `log_level`，但 §5.1/§11.1 要求持久化；另需持久化 `show_summary`、`notify_expire_sec`、`seen_limit`、`fail_warn_threshold`、`next_feed_id` | 按 §4.5 追加到 CONF 段尾；旧读取器忽略尾部多余字节，新读取器按剩余长度逐个探测 |
| 3 | §4.3 | 未说明一个 batch 是否可跨源 | 一次调度唤醒 = 一个 batch，可含多个源；`history --feed` 按条目过滤 |
| 4 | §5.2 vs §9.2 | §5.2 `silent`=只入库不通知，§9.2 又说 silent 源加 `<audio silent="true"/>` | `silent=1` 完全不发 Toast（以 §5.2 为准）；`<audio silent>`/`SuppressPopup` 只服务 `quiet_policy=suppress` |
| 5 | §7.5 | 未提 `WinHttpCrackUrl` 的限制 | 实测 `ICU_ESCAPE` 直接返回 87，改用 `dwFlags=0` 并自行做路径百分号编码 |
| 6 | §10.1 | 选项表缺 `--uninstall`，但 §9.1 明确要求"`--uninstall` 时清理" | 补上该选项（客户端路径，用户级） |
| 7 | §10.3 | `add` 的"立即生效"在 `first_run_seed=0` 时语义不明 | 该配置下 `add` 不做基线抓取，提示"下一轮会按普通新条目通知" |
| 8 | §12.1 | 文件清单没有命令层 | 增加 `Commands.cpp/.h`：本地模式与管道模式共用同一份命令实现 |
| 9 | §14.3 | 写"双击 → 弹窗提示用法后退出"，与 §3.5/§16.1"双击进 REPL"矛盾 | 以 §3.5/§16.1 为准，已改写该验收项 |
| 10 | §4.4 | 首次运行时还不存在"上一次成功写入" | 第一次写入不生成 `.bak`；第二次起每次写前整份复制 |
| 11 | §9.3 | 合并通知"点击无动作" | 不写 `activationType/launch`，点击自然无动作；单条通知用 `protocol` + 链接 |
| 12 | §6.2 | "走 catchup 逻辑"含义未定义 | 唤醒后强制抓取**全部启用源**（不受 next_due 限制），并重算调度 |
| 13 | §11.2 | 日志行格式示例 | 级别名左对齐补空格到 5 列：`[err  ] [warn ] [info ] [debug]` |
| 14 | §3.5 | `AllocConsole` 后光标/句柄细节 | 自建控制台后重开 `CONOUT$`/`CONIN$`，并 `SetConsoleTitleW("WinMsgRSS")` |

