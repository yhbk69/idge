# src/ — 源码功能域结构

`src/` 按功能域分为五组（模块化原则：**每个域单一职责、依赖单向**）。目录名在 2026-12 重组中统一为职责全称，本文件与当前目录一一对应。

```
src/
├── main.cpp  head.h          # 入口：EGL 初始化、data/ 旧布局迁移
├── base/     基础设施域       # buffer queue config imaging system_info runtime_paths.h perf_probe.h
├── media/    视频管线域       # reader(FFmpeg硬解/硬编环形录像) media_runtime+rga_converter.h(RGA 封装) server(报警媒体的内嵌 http 文件服务)
├── ai/       推理与模型应用域  # yolo11(推理核心) task(模型库注册表 + 检测任务) recognition(人脸)
├── business/ 业务域           # alarm geofence guards(登高/动火守护规则引擎) service(点名/盘点) session(扫码登录会话)
│                             # database(报警库+业务库) sip(GB28181) pad(Pad 接口 v1 服务端) websocket(Pad↔Aibox 客户端 + 本机报警上行，旧协议待退役) onvif
└── ui/       界面域           # mainwindow pages dialogs widgets render video core(主题/Qt助手 + qss与字体图片资源)
```

## 依赖方向（禁止反向）

```
base ← media ← ai ← business ← ui
```

- **base**：零业务依赖。队列/DMA 缓冲/配置解析/图像读写与绘制（`imaging/`）/设备指标采样（`system_info/`）/运行时路径与采样开关。
- **media**：解码、色彩转换、硬件编码环形录像。产出帧与检测结果，不含业务判定。
  `server/` 是报警上行的内嵌 http 静态文件服务（ZLMediaKit `mk_*` 的**全工程唯一封装点**，
  进程级单例、`mk_env_init` 不可重入，所以起在 frmMain、停在 main.cpp 事件循环之后）。
- **ai**：RKNN 推理、模型库注册、检测任务、人脸桥接（调 `tools/face_recognition` 产物）。
- **business**：报警/围栏/点名/盘点业务逻辑（含点名/盘点的任务目录组织 `service/task_manager`）、
  扫码登录会话（`session/`）、两套持久层（QtSQL `data/idge.db` + sqlite3 `roll_call.db`，`database/`）、
  GB28181 设备侧推流（`sip/`，纯 UDP/TCP socket + FFmpeg 复用/打包）、Pad 接口 v1 服务端（`pad/`，
  机制见 `src/business/pad/README.md`）、Pad↔Aibox WebSocket 客户端与
  本机报警上行（`websocket/`：入站报警解析 + 心跳重连，出站 `alarm_info`/`media_begin`/`media_failed` 组装、
  内存队列、水位闸门、ack/退避、媒体读盘泵）。`websocket/` 不 include 任何 media 域头——文件服务地址由
  ui 侧算好注入（`AlarmUplink::setMediaBaseUrl`，反向依赖在这条线上断掉）；引擎与 socket 全程
  只在 GUI 线程被碰，读盘在 `MediaPump` 后台线程做完再投递回来。
- **ui**：窗口（`mainwindow/` 主窗体与登录门禁、`pages/` 页面控件、`dialogs/` 独立弹窗）、
  业务控件与对话框（`widgets/`）、渲染（`render/` EGL/GL、`video/` 视频窗口与解码），
  以及主题/Qt 助手/皮肤与字体图片资源（`core/`）。仅被 main.cpp 装配。

同域内模块互引允许；跨域只允许右侧引左侧。

## include 约定

一律**平铺**（`#include "xxx.h"`），由根 `CMakeLists.txt` 的 per-module `include_directories` 解析；
禁止 `../` 相对与模块前缀写法（重组中已全部清除，新增代码请保持）。

## 运行时数据

所有运行时产物路径的唯一事实源是 `base/runtime_paths.h`（`data/` 约定 + 旧布局自动迁移），
业务代码不得写路径字面量。⚠ `data/` 是**相对当前工作目录**的：`run.sh` 会先 `cd` 进
`build/build_rk3588_linux`，所以经它启动时真正读写的是构建目录下的那份 `data/`，
不是源码根的 `data/`（`model/`、`3rdparty/` 由 CMake 在构建目录挂了软链回源码根，不受影响）。
模型仓库 `model/` 遵循外部约定，不在 data/ 内。

各模块细节见各级 `README.md`；根 [README](../README.md) 第五节有全量索引。
