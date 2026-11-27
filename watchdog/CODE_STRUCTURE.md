# watchdog 代码结构

## 1. 定位与边界

`watchdog/` 是一个**完全独立的 C++ 工程**，与 Qt 主应用（`src/`、`CMakeLists.txt`、`docs/`）零耦合：

- 不 include、不链接主项目任何头文件/库；不加入根 `CMakeLists.txt`。
- 与主应用之间只有两件事：**按路径读写** `config/idge.json` / `model/*` 文件，以及 **fork/exec/wait/kill** 管理 Qt 进程组。没有 IPC、共享内存、DBus 通道。
- 设备状态从 `/proc` + `statvfs` + NPU debugfs 直接采集，版本从 agent 独占的 `version.json` 读，Qt 是否活着由 `waitpid` 判断——不需要向 Qt 问任何事。

一份源码、两个角色，靠 **CMake 编译开关** `-DWD_ROLE` 区分：

| 角色 | 平台 | 产物 | 说明 |
|---|---|---|---|
| `device` | RK3588 / aarch64（Linux） | `idge-watchdog` | 设备端守护：拉起/监控 Qt、心跳上报、配置/模型/应用更新 |
| `server` | x86_64 / 任意（Linux/Windows） | `idge-ws-server` | 服务端：接设备 WebSocket + Web 控制台 |
| `all`（默认） | 视平台 | 两者 + tests | 本机调试用 |

服务端是跨平台纯代码（`net.hpp` 封装 POSIX socket / Winsock2），设备端含 Linux 专有调用（`fork/execve`、`/proc`、`statvfs`）。

## 2. 目录总览

```
watchdog/
├── CMakeLists.txt                 工程定义、WD_ROLE 角色开关、老工具链兼容
├── bin/
│   └── start-idge.sh              Qt 启动包装脚本（动态发现 Wayland/X 环境）
├── common/                        公共库（全部 header-only，inline）
│   ├── json.hpp                   极简 JSON 解析/构造/序列化
│   ├── hash.hpp                   SHA1 / MD5 / Base64 / RFC6455 Accept
│   ├── net.hpp                    跨平台 socket：connect/listen/accept/recv/send
│   ├── ws.hpp                     WebSocket 帧编解码、客户端/服务端握手
│   ├── proto.hpp                  协议常量、消息信封、通用字段校验
│   ├── util.hpp                   日志/时间/文件原子写/路径/配置脱敏/版本存储
│   └── http.hpp                   内置 HTTP 客户端 + curl 下载封装
├── device/                        设备端（仅 Linux 编译）
│   ├── main.cpp                   入口：加载配置 → 信号 → Watchdog::run()
│   ├── config.hpp                 watchdog.json 解析、字段校验与默认值
│   ├── sysinfo.hpp                CPU/内存/磁盘/NPU/uptime 采集
│   ├── process.hpp                Qt 进程组管理（拉起/监控/退避重启/优雅停止）
│   ├── updater.hpp                配置/模型/应用更新编排 + 事务回滚 + pending 状态
│   └── watchdog.hpp               WS 长连接、心跳线程、命令路由、断线重连
├── server/                        服务端（跨平台）
│   ├── main.cpp                   入口：参数/配置解析、信号处理、启动服务
│   ├── server.hpp                 单端口 WS+HTTP、设备表、心跳历史、命令跟踪、API
│   └── console.hpp                零依赖单文件中文 Web 控制台（内联 HTML/CSS/JS）
├── config/
│   ├── watchdog.example.json      设备端配置样例（占位地址）
│   ├── server.example.json        服务端配置样例
│   ├── version.example.json       版本清单样例（sys_version/各模型版本与 md5）
│   ├── watchdog.json              设备端实际部署配置（含真实地址/token）
│   └── watchdog.e2e.json          端到端联调临时配置（manage_qt=false）
├── deploy/
│   ├── idge-watchdog.service      system 级 service 样例（**板端不推荐**）
│   └── idge-watchdog-user.service systemd --user service（**板端实际使用**）
├── tests/
│   └── smoke_test.cpp             56 项冒烟测试（JSON/hash/WS帧/协议/原子写/脱敏）
└── state/ logs/                   运行时目录（版本状态、日志，非源码）
```

## 3. 公共库 `common/`（header-only）

所有自由函数均为 `inline`，因此每个可执行只有一个 `.cpp`，无链接符号冲突。

| 文件 | 关键 API | 职责 |
|---|---|---|
| `json.hpp` | `Json::parse/dump/get/set/at/members/isXxx` | 自研极简 JSON，无第三方依赖；定长 ID/时间戳用 `integer()` 避免精度问题 |
| `hash.hpp` | `sha1Bytes/base64/websocketAccept/md5File/md5Bytes` | RFC6455 Accept 握手、固件 MD5 校验。已知向量：`x3JJ...→HSmrc...`、`dGhl...→s3pPL...` |
| `net.hpp` | `connectTo/listenOn/acceptClient/sendAll/recvSome/closeSocket` | socket 抽象；`RecvStatus` 区分 `Ok/WouldBlock/Closed/Error`；非阻塞 poll 模型 |
| `ws.hpp` | `Connection::handshakeClient/handshakeServer/sendText/poll/close` | RFC6455 帧掩码/解帧、分片重组、ping/pong；服务端升级不看路径（`/ws` 可用） |
| `proto.hpp` | `envelope/parse/validate/newId/nowMs`、`kXxx` 常量 | 统一信封 `msg_type/dev_id/ts/proto_ver/[msg_id]/data`；协议版本固定 `1.0` |
| `util.hpp` | `atomicReplace/readFile/writeFile/ensureDir/redact/VersionStore` | 原子替换（临时文件+fsync+rename）、`gb28181.password`/token 脱敏、**开机 pending 回滚状态** |
| `http.hpp` | `httpGet/curlDownload/shellSafe` | 内置 HTTP（Content-Length + 重定向，不支持 chunked）；HTTPS 固件走 `curl`，URL 严格字符白名单 |

### 协议消息类型（`proto.hpp`）

- 设备 → 服务端：`device_status`（兼心跳）、`cfg_report`、`cfg_ack`、`ota_ack/progress/result`、`model_ack/progress/result`、`cmd_ack`、`ping`
- 服务端 → 设备：`cfg_get`、`cfg_set`、`model_update`、`ota_cmd`、`app_restart`、`device_alarm`、`pong`
- 错误码：`0` 成功 / `1` MD5 / `2` 超时 / `3` 磁盘 / `4` 写入 / `5` 版本校验失败回滚
- 下发指令自动生成 `msg_id`，设备所有应答回带该 ID，服务端据此把 ack/progress/result 关联成完整状态链（progress 例外：按设备最近活动命令回退关联）。

## 4. 设备端 `device/`

### 4.1 `main.cpp`
加载 `watchdog.json`（`--config` 指定）→ 注册 SIGINT/SIGTERM → `Watchdog::run()`。配置非法直接报错退出。

### 4.2 `config.hpp`
`Config` 聚合所有配置。关键字段：

| 字段 | 含义 |
|---|---|
| `device_id` / `server_url` / `token` | 身份、WS 地址（`ws://host:port/ws`）、鉴权 token |
| `config_path` | 主程序 `idge.json` 路径（远程改配置的落点） |
| `version_file` | agent 独占的版本清单（心跳里 `sys_version` 来源） |
| `heartbeat_interval_s` | 心跳周期（最小 3s） |
| `manage_qt` | 是否由 watchdog 管理 Qt 生命周期（联调时设 false） |
| `check_config_command` | 配置预校验命令（指向真 `idge --check-config`，无需 GUI） |
| `allowed_download_hosts` / `allowed_write_prefixes` | 下载域名白名单、可写路径白名单（防远程任意写） |
| `qt.command` / `env` / `unset_env` / `inherit_env` | Qt 启动命令与环境变量注入 |
| `qt.graceful_stop_s` / `restart_backoff_s` | 优雅停止宽限、退避重启序列（默认 1/2/5/10/30s） |

### 4.3 `sysinfo.hpp`
`/proc/stat` 双采样算 CPU、`MemTotal-MemAvailable` 算内存、`statvfs("/")` 算磁盘、`/proc/uptime` 算 uptime；NPU 读 `/sys/kernel/debug/rknpu/load`，取不到填 0 并标 `npu_available=false`，采集失败不拖垮心跳。

### 4.4 `process.hpp`
`fork/execve` 拉起 Qt，**独立进程组**（`Setpgid`）→ 崩溃按退避重启；停止时 `SIGTERM → 宽限 5s → SIGKILL` 整个进程组（连 `face_recognition`、`rknn_yolo11_demo` 一起收）。带锁 + atomic 状态，避免心跳线程与更新线程竞态。子进程 `chdir/setgid/setuid` 失败时用 async-signal-safe 的 `write` 报错后 `_exit(127)`，绝不静默以 root 拉起 Qt。

### 4.5 `updater.hpp`
所有更新统一编排：**收指令 → 预校验/下载+MD5 → 停 Qt → 备份 → 原子替换 → 起 Qt → 存活验证 → 成功上报 / 失败回滚**。

- `cfg_get`：回传 `idge.json`，`redact()` 脱敏密码/token。
- `cfg_set`：`patch` 合并（跳过 `***` 占位符）→ 写临时文件 → 调 `idge --check-config` 预校验 → 备份 → 原子写 → 重启 Qt。
- `model_update` / `ota_cmd`：支持 `items` 多文件与 tar.gz 整包；MD5 校验；目标路径白名单化。
- `Transaction` RAII 记录备份条目，`state/pending.json` 保证断电后开机自检回滚。
- 更新期间 `busy_=true`，心跳线程照常上报（携带 `updating`），但不再抢进程锁。

### 4.6 `watchdog.hpp`
主循环：延迟 `start_delay_s` 起 Qt → 心跳线程 → WS 连接循环（指数退避重连）。`onMessage()` 做协议校验、`dev_id` 过滤、类型过滤（忽略自产消息）、忙时丢弃，再交给 `updater_->handle()`。`sendStatus()` 组装 `device_status`（系统指标 + 版本 + `app_running` + 模型清单）。

### 4.7 `bin/start-idge.sh`（关键启动包装脚本）
**不要直接把 `qt.command` 指向真 `idge`**。板端是 GNOME Wayland 会话，主程序 `src/main.cpp` 的判定逻辑是：

- `WAYLAND_DISPLAY` + `XDG_RUNTIME_DIR` 都有 → 原生 wayland 插件（正常，Mali-G610 EGL DMA-BUF）
- 只有 `DISPLAY` → 强制 `QT_XCB_GL_INTEGRATION=xcb_egl` → XCB + Mali 在 `libmali.so.1:wl_egl_window_retain()` **段错误（exit 139）**

脚本动态发现 `/run/user/<uid>/wayland-N` 导出 `WAYLAND_DISPLAY`（兜底从 Xwayland 进程环境取），注入 `DISPLAY`、mutter 动态 auth 文件（`~/.Xauthority` 是过期 cookie，不能用）、`XDG_RUNTIME_DIR`、`DBUS_SESSION_BUS_ADDRESS`，最后 `exec` 真程序。`check_config_command` 仍指向真 `idge --check-config`（不需要 GUI 环境）。

## 5. 服务端 `server/`

### 5.1 `main.cpp`
`--config` / `--port` / `--token` / `--offline-after` / `--log-file` 参数。配置文件可覆盖默认值；命令行 `--token` 优先于配置文件。启动日志打印控制台地址与 WS 地址。

### 5.2 `server.hpp` — `WsServer`
- **单端口**：同时服务设备 WS 升级和浏览器 HTTP。
- **设备表**：每台设备保存心跳历史（默认 180 条）、脱敏配置快照、消息日志；`offline_after_s`（默认 30s）超时判离线。
- **命令跟踪**：下发生成 `msg_id`，按 ID 把 ack/progress/result 关联成 `sent→acked→progress→done/failed` 状态链；告警环形缓存；设备别名。
- 用 `recursive_mutex` 简化锁管理（管理面 QPS 极低）。
- HTTP API：

| 方法 | 路径 | 用途 |
|---|---|---|
| GET | `/`、`/index.html` | Web 控制台 |
| GET | `/api/devices` | 设备列表（在线/版本/CPU/内存/磁盘/NPU/Qt 状态/重启次数） |
| GET | `/api/detail?dev_id=` | 单设备详情：历史样本、配置快照、命令记录、告警 |
| GET | `/api/commands` | 全部下发指令及状态 |
| GET | `/api/alarms` | 告警列表 |
| GET | `/api/log` | 消息日志（可过滤） |
| POST | `/api/send` | 下发指令：`{dev_id, msg_type, data}` |
| POST | `/api/alias` | 设置设备别名 |

### 5.3 `console.hpp`
零外部依赖单文件中文控制台：设备卡片网格、CPU 实时曲线、配置查看与编辑下发、表单化指令下发（cfg/model/ota/restart/alarm/ping）、命令跟踪表、日志过滤。内联 HTML/CSS/JS，无 CDN。

## 6. 数据流

```
                        设备端（aarch64）                     服务端（x86/任意）
┌───────────────────────────────────────────┐        ┌─────────────────────────────┐
│ Watchdog::run()                           │        │ WsServer 单端口 :9000       │
│  ├─ ProcessManager ──fork/exec──> start-idge.sh     │  ├─ /ws  设备 WebSocket     │
│  │                        └──exec──> idge (Qt)     │  │   └─ device_status 入库   │
│  ├─ heartbeatLoop ──10s──> device_status ──────────────────> 设备表/历史/告警      │
│  └─ WS poll ──命令──> Updater::handle()            │  └─ HTTP 控制台 <──/api/*────┘
│         ├─ cfg_get/cfg_set  (idge.json)            │
│         ├─ model_update/ota_cmd (HTTP+MD5)         │ 浏览器 ──POST /api/send──> 下发
│         └─ app_restart / ping                      │
└───────────────────────────────────────────┘        └─────────────────────────────┘
```

## 7. 构建与测试要点

- CMake 最低版本兼容 **2.8.12**：`project(NAME CXX)`（非 `LANGUAGES`）、老 cmake 用 `-std=c++11` + `-lpthread`（绕过 CentOS 7 的 `FindThreads` 探测 bug）、不用 INTERFACE 库/`target_compile_features`/`add_compile_definitions`；现代 cmake 仍用 C++17。
- `watchdog-tests` 含 56 项纯标准库测试，本机无编译器也能由目标平台执行。
- 本机 Windows 无 C++/CMake 工具链，编译与联调只能在目标机上做。

编译、配置、运行、开机自启的完整步骤见同目录 **`BUILD_AND_USAGE.md`**。
