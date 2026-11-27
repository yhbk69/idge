# watchdog 编译与使用

一份源码两个角色，靠 CMake 编译开关 `-DWD_ROLE=device|server|all` 区分。设备端拿到 aarch64 板机编，服务端拿到 x86 机器编，**代码只有一份**。

## 1. 编译

### 1.1 设备端（RK3588 / aarch64）

环境： Ubuntu 24.04、g++ 13.3、cmake 3.28（原生编译，无需交叉工具链）。

```bash
cd /home/pi/cc/idge_work/watchdog
cmake -S . -B build -DWD_ROLE=device -DCMAKE_BUILD_TYPE=Release
cmake --build build -j4
ctest --test-dir build --output-on-failure
```

产物：`build/idge-watchdog`（约 297K）+ `build/watchdog-tests`。配置输出应显示 `role=device -> device=ON, server=OFF`。

### 1.2 服务端（x86_64，CentOS 7 已实测）

环境：CentOS 7、g++ 4.8.5、cmake 2.8.12。**老 cmake 不支持 `-S/-B` 语法**，用经典方式：

```bash
cd /home/sanyi/watchdog_server
mkdir -p build && cd build
cmake .. -DWD_ROLE=server -DCMAKE_BUILD_TYPE=Release
make -j4
ctest --output-on-failure
```

产物：`idge-ws-server`（约 198K）+ `watchdog-tests`（56/56 通过）。若 cmake ≥ 3.13，也可用 `cmake -S . -B build-server -DWD_ROLE=server` 新语法。

> CMakeLists 已兼容老工具链：cmake < 3.8 自动降级 C++11，cmake < 3.1 直接链接 `-lpthread`（绕过 CentOS 7 上 `FindThreads` 探测不到 pthread.h 的 bug），不使用 INTERFACE 库等新特性。现代 cmake 仍用 C++17。**不要改回 `LANGUAGES CXX` 或 INTERFACE 库写法**，否则 CentOS 7 编译失败。

### 1.3 工具链要求

| 端 | 需要 | 不需要 |
|---|---|---|
| 两端 | C++ 编译器、cmake 2.8.12+、make | Qt、OpenSSL、任何 3rdparty 库 |
| 设备端 | Linux（fork/proc/statvfs）、运行用户需能读 `/run/user/<uid>` 图形环境 | 交叉编译链（板机原生编译即可） |

## 2. 配置

### 2.1 服务端 `config/server.json`

```json
{
  "port": 9000,
  "token": "<强随机 token，两端必须一致>",
  "offline_after_s": 30,
  "history_size": 180,
  "log_size": 400,
  "log_file": "logs/server.log"
}
```

命令行参数（优先级高于配置文件）：`--config`、`--port`、`--token`、`--offline-after`、`--log-file`。

### 2.2 设备端 `config/watchdog.json`

必填：`device_id`、`server_url`、`token`、`config_path`；`manage_qt=true` 时 `qt.command` 必填。完整字段说明见 `CODE_STRUCTURE.md`。当前部署的关键值：

```json
{
  "device_id": "dev_rk3588_001",
  "server_url": "ws://123.59.0.11:9000/ws",
  "token": "<与服务端一致>",
  "config_path": "/home/pi/cc/idge_work/config/idge.json",
  "version_file": "/home/pi/cc/idge_work/watchdog/state/version.json",
  "check_config_command": "/home/pi/cc/idge_work/build/idge",
  "qt": {
    "command": "/home/pi/cc/idge_work/watchdog/bin/start-idge.sh",
    "work_dir": "/home/pi/cc/idge_work",
    "inherit_env": true,
    "env": {},
    "unset_env": ["QT_XCB_GL_INTEGRATION"]
  },
  "paths": { "watchdog_root": "/home/pi/cc/idge_work/watchdog", "...": "..." }
}
```

**两个必须注意的配置点：**

1. `qt.command` **必须指向 `bin/start-idge.sh`**，不要直接指向 `build/idge`。原因见第 5 节（Wayland/XCB 段错误）。`check_config_command` 则指向真 `idge`（`--check-config` 不需要 GUI 环境）。
2. `server_url` 中的 IP 填**服务端机器的 IP**，端口与服务端 `port` 一致，路径固定 `/ws`。

生成 token：`python3 -c "import secrets; print(secrets.token_urlsafe(24))"`，两端写入相同值。样例里的 `change-me` 上公网前务必替换。

## 3. 运行

### 3.1 启动顺序

**先起服务端，再起设备端 watchdog**（watchdog 是主动连接方）。

服务端（x86 机器）：

```bash
cd /home/sanyi/watchdog_server
nohup ./build/idge-ws-server --config config/server.json > logs/server.nohup 2>&1 &
```

设备端（临时手动跑，Xshell 里）：

```bash
cd /home/pi/cc/idge_work/watchdog
./build/idge-watchdog --config config/watchdog.json
```

浏览器打开 `http://<服务端IP>:9000/` 查看设备卡片、CPU 曲线、下发指令。

> **注意**：直接在 Xshell 里用 `nohup ... &` 跑 watchdog，断开 SSH 时进程可能随会话被回收。正式部署请用第 4 节的 systemd 自启，它完全脱离终端。

### 3.2 验证

服务端侧：

```bash
curl http://127.0.0.1:9000/api/devices          # 设备列表，online=true
curl "http://127.0.0.1:9000/api/detail?dev_id=dev_rk3588_001"  # 心跳历史/配置/命令
```

设备端 watchdog 日志（`logs/watchdog.log`）出现 `connected to ws://...` 且无 `Qt app exited` 即为正常。心跳默认每 10s 一条，服务端 `offline_after_s` 超时未收到则标记离线。

### 3.3 防火墙

服务端需放行 TCP 9000：

```bash
firewall-cmd --permanent --add-port=9000/tcp && firewall-cmd --reload
```

操作需 root/sudo。当前部署账号 `sanyi` 不在 sudoers，需管理员执行；云主机还要在安全组放行 9000。设备端可用 `timeout 5 bash -c "echo > /dev/tcp/<服务端IP>/9000"` 测试连通性。

## 4. 开机自启（板端，systemd --user）

**必须用 `systemd --user`，不要用 system 级 service（`/etc/systemd/system/`）。** 原因：user 会话环境天然带有 `DISPLAY` / `WAYLAND_DISPLAY` / `XAUTHORITY` / `XDG_RUNTIME_DIR` / `DBUS_SESSION_BUS_ADDRESS` 全套图形变量，且登录后启动保证 Wayland socket 已就绪。system 级 service 缺失 `WAYLAND_DISPLAY`，会让 Qt 走崩溃路径。

```bash
# 安装（一次性）
mkdir -p ~/.config/systemd/user
cp /home/pi/cc/idge_work/watchdog/deploy/idge-watchdog-user.service \
   ~/.config/systemd/user/idge-watchdog.service
export XDG_RUNTIME_DIR=/run/user/1000
systemctl --user daemon-reload
systemctl --user enable idge-watchdog.service    # 开机自启
systemctl --user start  idge-watchdog.service    # 立即启动
```

service 关键点：`After=graphical-session.target`（等图形会话就绪）、`Restart=on-failure` + `RestartSec=5`（崩溃自动拉起，间隔避免 RKNN 反复初始化打满 NPU）。

日常管理：

```bash
export XDG_RUNTIME_DIR=/run/user/1000    # Xshell 里需要导出，否则 systemctl --user 找不到总线
systemctl --user status  idge-watchdog
systemctl --user restart idge-watchdog
systemctl --user stop    idge-watchdog
systemctl --user disable idge-watchdog   # 取消自启
```

systemd 管理的进程脱离终端，**断开 Xshell 不影响运行**。

## 5. 常见问题排查

### 5.1 Qt 启动约 2 秒后退出（`Qt app exited; next start in 10s`）

这是段错误（exit 139），崩溃在 `libmali.so.1:wl_egl_window_retain()` ← `QXcbIntegration::createPlatformWindow`。根因：环境变量缺 `WAYLAND_DISPLAY`，Qt 主程序误判为 X11 会话，强制 `xcb_egl` 导致 XCB + Mali 冲突。

- 确认 `qt.command` 指向 `bin/start-idge.sh`（脚本会动态发现 `wayland-0` 并导出 `WAYLAND_DISPLAY`）。
- 确认 `qt.unset_env` 含 `QT_XCB_GL_INTEGRATION`，且 `qt.env` 不要手动注入 GL 相关变量。
- 查 `logs/qt-launch.log` 应看到 `WAYLAND_DISPLAY=wayland-0`。
- 不要用 system 级 service（见第 4 节）。

修复后 GL 走 EGL DMA-BUF + Mali-G610 硬件加速，日志可见 `Video renderer mode= auto (EGL DMA-BUF first)`。

### 5.2 Qt 报 `Authorization required, but no authorization protocol specified`

板端 Xwayland 用 mutter 动态 auth 文件 `/run/user/1000/.mutter-Xwaylandauth.<随机>`，而 `~/.Xauthority` 是过期 cookie（`:2/:3/:10`）。`start-idge.sh` 会优先选 mutter auth，不要手动改成 `~/.Xauthority`。

### 5.3 服务端 9000 连不上

依次检查：服务端进程在跑（`pgrep -x idge-ws-server`）、本机 `curl 127.0.0.1:9000` 通、firewalld/安全组放行、设备端 `server_url` IP 正确。

### 5.4 修改配置后担心写坏变砖

`cfg_set` 在落盘前会调用 `idge --check-config` 预校验，失败自动回滚；所有文件写入走「备份 → 原子替换 → 校验 → 失败回滚」，`state/pending.json` 保证断电后开机自检回滚。不要绕过这些机制直接改文件。

### 5.5 心跳正常但看不到某设备

检查 `device_id` 是否重复（服务端按 dev_id 索引）、token 是否一致（不一致 WS 握手失败）、服务端 `offline_after_s` 是否过短。

## 6. 部署实测记录（2026-11-26）

| 项 | 设备端 | 服务端 |
|---|---|---|
| 主机 | `192.168.0.22`（pi/pi，NanoPC-T6-Plus） | `123.59.0.11:22333`（sanyi，CentOS 7） |
| 源码目录 | `/home/pi/cc/idge_work/watchdog` | `/home/sanyi/watchdog_server` |
| 工具链 | g++ 13.3 / cmake 3.28 | g++ 4.8.5 / cmake 2.8.12 |
| 编译 | 零警告，测试 1/1 | 零警告，测试 56/56 |
| 运行方式 | systemd --user 自启（已 enable） | nohup 常驻 |
| 联调结果 | Qt 正常拉起、心跳跨公网持续上报 | 设备在线、历史/CPU/命令跟踪正常 |

限制：零第三方依赖，**不支持 `wss://`**（公网建议 nginx/stunnel 终止 TLS）；内置 HTTP 不支持 chunked；设备侧精确卡死检测、agent 自更新、整机 A/B 分区刷写均未实现（属后续阶段）。
