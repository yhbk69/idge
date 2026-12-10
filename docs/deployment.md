# IDGE 部署文档（RK3588）

本文覆盖从构建、打包到现场部署与验证的完整流程：目标设备为 RK3588 aarch64 Linux（与构建板同 BSP 基线），使用方式为触屏。配置键的完整语义见根 [README.md](../README.md) 第二节，模块机制见各级 README。

## 1. 构建

```bash
./build-linux.sh -t rk3588 -b Release
```

前置条件：

- `3rdparty/ffmpeg-rkmpp/` 已就绪（带 rkmpp 硬解支持的 FFmpeg 6.1，需板子原生编译，步骤见根 README 第二节）。
- Qt5 实际路径以 `build/build_rk3588_linux/CMakeCache.txt` 的 `Qt5_DIR` 为准；打包脚本自动读该缓存。
- OpenCV 用系统 apt 版本（4.6），其长尾依赖由打包脚本的 ldd 闭包收集一并随包。

## 2. 自包含打包

```bash
./package-linux.sh            # 缺省输出到仓库上级目录
./package-linux.sh -o /tmp    # 指定输出目录
```

产物为 `idge-<日期>-<git哈希>-rk3588.tar.gz`（实测约 307M，解压约 538M）；工作区有未提交改动时哈希带 `-dirty` 后缀。脚本按顺序完成七步：

1. 增量编译 + install：CMake 用 `$ORIGIN/../lib` 重链主程序（`face_recognition` 为 `$ORIGIN/../../lib`），剥掉构建期指向源码树的绝对 RPATH；随后用 readelf 断言 RPATH 正确。
2. 铺资源（保持"cwd 即工作区根"约定，见 `src/base/runtime_paths.h`）：`model/face`、`model/library`、`assets/`、`3rdparty/ppocrv4/`（保持 bin+lib 原结构，其 RUNPATH 为 `$ORIGIN/../lib`）、`config_example.json`、`sql/`（参考用，建表在代码内幂等执行）、`icon.png`。`data/` 与 `model/onnx|train|tools|audio` 不进包。
3. 精选 Qt 插件进 `plugins/`（platforms：xcb/eglfs/linuxfb/minimal/minimalegl/offscreen/vnc，另有 sqldrivers、imageformats、iconengines、audio、generic、egldeviceintegrations、platforminputcontexts 等 9 类）；`bin/qt.conf` 把 Plugins 指到包内。
4. 收集 ldd 闭包进 `lib/`（种子 = 主程序、face_recognition、全部插件；`cp -L` 按 SONAME 落盘）。glibc 核心与 GPU/显示驱动栈用板子系统那份，其余全部随包。
5. 依赖在本机解析不了的插件直接剔除并告警。
6. 自包含校验：只给包内 `LD_LIBRARY_PATH` 对全部种子再跑 ldd，出现 `not found` 即报错退出、不出包。
7. 生成 `run.sh`、`install.sh`、`VERSION` 并打 tar。

### 包布局

```
idge-<日期>-<哈希>-rk3588/
├── run.sh              # 直接运行入口（flock 单实例锁 + 环境兜底 + cd 包根）
├── install.sh          # 一次性安装：桌面图标 + dash 固定 + 开机自启
├── icon.png
├── VERSION
├── bin/idge            # RPATH=$ORIGIN/../lib
├── bin/qt.conf
├── lib/                # 约 203 个库：Qt/OpenCV 及长尾/FFmpeg-rkmpp/rknnrt/mk_api/openssl1.1/libstdc++…
├── plugins/            # 9 类 Qt 插件
├── model/{face,library,README.md}
├── assets/test/{test.jpg,192.mp4,qr-login.json}   # 自检图/默认源/测试登录载荷
├── 3rdparty/ppocrv4/{bin,lib,…}
├── config_example.json
└── sql/idge_init.sql
```

`run.sh` 用 `flock -n` 保证单实例：触屏连点图标、自启与手点重叠都只会起一个实例；第二个实例立即以退出码 0 静默退出。

## 3. 现场部署步骤

安装是一次性操作（可远程代跑），之后设备纯触屏使用：

1. 把包传到设备（U 盘/网络），在文件管理器里解压 tar.gz。
2. 运行一次 `./install.sh`（加 `--no-autostart` 跳过开机自启）。它完成：
   - 复制到 `~/idge/releases/<包名>`，`~/idge/current` 软链指向它（用户级操作，无需 root）；
   - 写 `~/.local/share/applications/idge.desktop`（名称「施工行为监测与分析」，Exec 指 current/run.sh）；
   - 把图标固定到 GNOME dash，并复制一份到 `~/.config/autostart/idge.desktop` 实现登录自启；
   - 程序正在运行时拒绝安装（单实例锁被持有）。
3. 日常使用：点 dash/应用网格图标，或开机自启直接进程序。首启自动创建 `data/`（config.json、idge.db、alarms、backups、roll_call_data），默认 4 路指向自带测试片。

维护操作：

- **升级**：新包解压后再跑一次 `install.sh`，current 指向新版本目录。
- **回滚**：`ln -sfn releases/<旧包名> ~/idge/current`。
- **取消自启**：删除 `~/.config/autostart/idge.desktop`。
- **卸载**：删 `~/idge`、`~/.local/share/applications/idge.desktop`、`~/.config/autostart/idge.desktop`，并从 dash favorites 移除 idge.desktop。

## 4. 端口与网络暴露面

出厂配置（`config_example.json` 模板 + 代码默认值）下三个入站 TCP 口都在监听。部署前用 `ss -ltnp | grep -E '8090|8899|8900'` 核对"哪个口该在"。

| 方向 | 端口 | 何时存在 | 性质与提醒 |
|------|------|----------|------------|
| 入站 TCP | **8899**（`pad_http.port`） | `pad_http.enabled`，出厂默认开 | Pad 接口 v1 的 HTTP `/api/` 面：**明文、零鉴权、可写**——能路由到本机的任何设备都能改报警状态与围栏。不需要 Pad 写入时显式写 `pad_http.enabled=false`（关闭即不 bind）。可在调试设置页改端口，「保存并应用」即时生效 |
| 入站 TCP | **8900**（`pad_server.port`） | `pad_server.enabled`，出厂默认开 | Pad 接口 v1 的 WS 服务端：往外推报警，写不进来。明文、零鉴权；握手有 Origin 门（放行空 Origin 与 `android-app://*`，浏览器来源回 403） |
| 入站 TCP | **8090**（`alarm_uplink.media_http_port`） | `alarm_uplink` url 档开着，或 Pad 两面开着且未配 `pad_server.media_base_url` | 内嵌 http 静态文件服务，根 = `data/alarms` 绝对路径：**只读、明文、零鉴权**（目录索引已关，知道文件名即可取）。报警图片/片段、处置照片、围栏合成画面都从这个口出。想限来源网段可配库内 `http.allow_ip_range`（默认不限） |
| 出入站 UDP | 5060（`gb28181.platform.localSipPort`） | `gb28181` 段能凑出 platform + streams | GB28181 SIP 注册/心跳/MANSCDP 收发；RTP 推流另按 SDP 协商走 TCP/UDP |
| 出站 | 对端配置的 `websocket.server_url` | 填了地址才连（空 = 整条链路不启动） | 旧版报警上行/Pad↔Aibox WS 客户端，本机不监听。仅支持 `ws://`，`wss://` 当前不可用（Qt TLS 与 ZLM 的 OpenSSL 版本不匹配） |

要点：

1. 报警上行 `alarm_uplink.enabled` 默认 **false**，往外发数据需要人工开启。
2. 发给 Pad/平台的媒体地址里的主机部分，由内核默认路由 metric 最小的网卡决定（判据与复测见 `src/media/server/README.md`）。若板子上插了多个网络口/4G 模块，部署时确认默认路由在 Pad 可达的那张口上。
3. 要求"没有任何入站监听"的出厂做法：显式写 `pad_server.enabled=false` + `pad_http.enabled=false` + `alarm_uplink.enabled=false`。

### 网络隔离要求（部署前提）

本机的传输加密与鉴权由**网段隔离**兜底（部署前提）：

- 把盒子与 Pad、上级平台放在同一受控网段，禁止该网段之外的设备路由到 8090/8899/8900；需要时用交换机 ACL/防火墙只放行 Pad 与服务端地址。
- `data/alarms/` 整棵树经 8090 对外可读，图片/片段地址发给对端后按保留策略（按天 + 4GB 容量回收）删除，属 best-effort：对端需要长期留存要在收到时及时转存。
- 8899 的写面没有 Origin 门（对端是原生 App），"要不要开"是部署决定。

## 5. 首启配置

- 程序读 **当前工作目录**下的 `data/config.json`；缺文件时 ConfigManager 自动按默认值写出。想让现场用模板起步，可在安装后把包根 `config_example.json` 复制为 `data/config.json` 再改。
- 视频源在设置页「视频流管理…」维护；GB28181 参数只在 `config.json` 的 `gb28181` 段配置（无此段即不推流）。
- 模型权重随包在 `model/`；权重缺失只影响对应业务页，弹窗告警，视频监控主功能不受影响。

## 6. 部署后验证

不依赖 GUI 的冒烟（可在 SSH 里做）：

```bash
cd <解包目录>
QT_QPA_PLATFORM=offscreen ./run.sh   # 看日志：NPU 模型加载、data/ 自建、无 error while loading shared libraries
```

- 查 `/proc/<pid>/maps` 确认 Qt/OpenCV/FFmpeg/rknn/mk_api 全部解析自包内 `lib/`。
- 单实例：起一个实例后再跑 `run.sh`，第二个应立即退出码 0、零输出。
- 端口：`ss -ltnp | grep -E '8090|8899|8900'` 对照第 4 节表格。
- Pad 链路：Pad 连 `ws://<盒IP>:8900/` 收报警推送；浏览器/工具访问 `http://<盒IP>:8899/api/health` 应返回 200。
- 冒烟会在包内生成 `data/`（含测试片产生的报警）；该副本若要交付首启，先删掉 `data/`。
- 清理进程用 `pkill -x idge`（按名字精确匹配）。

## 7. 已知坑

- **黑屏**：必须加载 Mali EGL（`/usr/lib/aarch64-linux-gnu/mali/`，系统 ldconfig 生效）。换过显示栈后核对 `ldd ./bin/idge | grep -i egl` 落到哪个实现。
- **改了配置没生效**：确认改的是哪个 `data/config.json`——桌面图标/自启启动的读 `~/idge/current/data/`，手动在别处启动的读那个 cwd 下的。
- 内核驱动（NPU/Mali/VPU）随板卡镜像，打包只带用户态库；目标板必须与构建板同 BSP 基线，`librknnrt` 要求 NPU 驱动版本配套。
- 主程序与 face_recognition 以 DT_RPATH 方式链库（依赖闭包可传递解析，libmk_api 的 openssl1.1 靠这条）。
- install 日志里的 `Install configuration: "Debug"` 是 cmake_install.cmake 未传 BUILD_TYPE 时的默认提示，实际构建类型以 CMakeCache 的 `CMAKE_BUILD_TYPE` 为准（当前 Release）。

## 8. 相关文档

- 打包脚本：仓库根 `package-linux.sh`；构建章节：根 [README.md](../README.md) 第二节
- 运行时路径约定：`src/base/runtime_paths.h` 与 `src/base/README.md`
- 接口契约：[docs/protocol/edge-pad-v1.md](protocol/edge-pad-v1.md)、[docs/protocol/qr-login-edge-v1.md](protocol/qr-login-edge-v1.md)
- 媒体文件服务语义：`src/media/server/README.md`
