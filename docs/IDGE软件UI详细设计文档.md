# IDGE 软件 UI 详细设计文档

| 项目 | 内容 |
|---|---|
| 文档版本 | v1.0 |
| 基线日期 | 2026-12-04 |
| 代码基线 | `develop` 分支，提交 `b80413e` |
| 适用对象 | IDGE（RK3588 施工行为监测与分析系统）桌面客户端 |
| 文档性质 | 基于现有代码、README 与实测记录反推的**现状型详细设计**；不是需求原稿 |
| 主要读者 | UI/前端开发、现场实施、测试与验收人员 |

> 假设：用户未另行指定软件，本文以当前仓库的 IDGE 客户端为对象。若目标是另一套软件，可保留第 2～8 章的结构，替换业务页面清单与视觉令牌。

---

## 1. 设计目标与硬约束

### 1.1 产品定位

IDGE 是部署在工地现场的嵌入式视觉分析终端，负责四路视频监控、报警产生与查询、施工行为识别、人员点名、设备盘点、电子围栏与流/模型配置。UI 的核心任务不是"展示尽量多的信息"，而是让现场人员在强光、戴手套、无虚拟键盘的条件下，稳定完成少量高频动作：

1. 开工扫码登录，确认"当前记的是哪一班"；
2. 看四路实时画面与报警；
3. 查看/确认/处置报警，必要时取证拍照；
4. 人员点名与设备盘点；
5. 维护视频流、模型、通道与围栏配置；
6. 收班退出登录并停掉检测。

### 1.2 目标硬件

| 项 | 实测值 | 设计含义 |
|---|---|---|
| 板卡 | RK3588 | OpenGL ES 3.0 + EGL/Mali，视频走 DMA-BUF 零拷贝 |
| 主屏 | DSI-1，1920×1200 | 逻辑像素等于物理像素，未启用 HiDPI 缩放 |
| 触摸 | goodix-ts，10.1 寸电容屏 | ≈226 PPI，1 mm ≈ 8.9 逻辑 px |
| 输入方式 | 手指/手套点击，无虚拟键盘 | 禁止"打字型"交互；检索、跳页、建任务一律点选/模板 |
| 窗口 | 真全屏 `_NET_WM_STATE_FULLSCREEN` | 覆盖 dock；`setGeometry` 无效 |

### 1.3 三条不可破坏的约束

1. **门挡的是检测与报警产生，不是整个进程的网络出口。** 登录前 GB28181、WsClient、备份定时器照常按配置运行；UI 不得把"未登录 = 进程全静默"写进说明。
2. **摄像头设备节点全局唯一。** 登录扫码与智能识别扫码共用 `QrScanDialog`，不能同时打开；登录页不常驻预览，句柄数在扫码窗关闭后归零。
3. **配置落盘是整份 JSON 截断重写。** 任何初始化灌值都必须 `blockSignals`，任何 handler 都必须先比较"值是否真的变了"，否则进一次设置页就写盘两次。

---

## 2. 总体架构

### 2.1 分层

```
src/main.cpp                进程级初始化、信号、主窗生命周期、退出清理
    └─ src/ui/mainwindow          顶层窗体与页面装配（frmMain、LoginWidget、业务页、配置页）
        ├─ src/ui/widgets   可复用控件：视频/报警/看板/围栏/扫码/详情弹窗
        └─ src/ui/core      设计令牌、主题、QSS、屏幕/字体/触屏策略、全局拖动
    └─ src/business/*            会话、二维码解码、点名/盘点服务、围栏、报警管理
    └─ src/media/reader     解码线程、DMA-BUF 帧生产
```

`core` 不反向依赖 `form/widgets`；业务规则放在 `biz`，UI 层只负责呈现、发信号与调用服务，不在界面里保存第二套解析规则。

### 2.2 启动顺序

`src/main.cpp:119-301` 的顺序是接口契约，调整前必须评估副作用：

```text
RuntimePaths::migrateLegacy()
  → qputenv(QT_XCB_GL_INTEGRATION=xcb_egl)
  → AA_DontUseNativeDialogs
  → QApplication
  → QSurfaceFormat(OpenGLES 3.0, DoubleBuffer)
  → qRegisterMetaType<RenderFrame>
  → QtHelper::initMain / initOpenGL / AppInit::start
  → setFont(24) / setCode / setTranslator
  → installMessageBoxTextFilter / installThemeFilter / installTouchDialogPolicy
  → AlarmManager::initDatabase / loadAlarmsFromDatabase
  → initializeMediaRuntime / Gb28181Manager::start（按配置）
  → signal(SIGTERM/SIGINT/SIGSEGV/SIGABRT/SIGBUS)
  → frmMain w(gb28181.get())        // 只构造一次
  → 备份 / 清理 / 退出轮询定时器
  → setFormInCenter + showFullScreen + canMove=false
  → a.exec()
  → ~frmMain（停四路解码线程）→ 停 GB28181/RTSP/HTTP → DB sync
```

关键点：登录框**不是**在 `main()` 里先 `exec()` 出来的，而是 `frmMain::stackedWidget` 的第 0 页。这样 `ConfigManager::load()` 已执行、GB28181 生命周期不被破坏、退出登录也不需要重建主窗。

### 2.3 主窗口结构

`frmMain` 构造顺序（`frmmain.cpp:160-207`）：

```text
setupUi → initForm → initStyle → initNewPages
        → initBusinessPages → initLeftMain
        → enableTouchScrollAll(this)
        → showLoginGate
```

- `widgetTitle` 与 `stackedWidget` **平级**，`widgetTop` 盖不住登录页，所以 `showLoginGate()` 必须显式 `ui->widgetTop->hide()`，登录成功再 `show()`。
- `sessionBadge_` 是 `widgetTitle` 的直接子件，用 `insertWidget(count()-1, ...)` 插在三钮区之前；刻意不放进 `widgetTop`，否则会被批量设成导航项并触发 `buttonClick()`。
- `widgetMenu`（最小化/最大化/关闭）整块隐藏：64 px 按钮里 glyph 仅 12 px，触屏按不准；程序级出口在登录页「退出程序」。
- 页面切换用 `setCurrentWidget(指针)`，不用索引，避免动态插页导致索引漂移。
- `btnExit` 必须按对象身份 `if (b == ui->btnExit)` 分派，且排除在 `setChecked` 循环之外。

---

## 3. 信息架构

### 3.1 顶层导航

顶部导航共 6 项，纯文字、无 icon，字号 `FS_NAV_TOUCH=26`：

| 顺序 | 文本 | 目标 | 备注 |
|---:|---|---|---|
| 1 | 视频监控 | `ui->pageMonitor` | 内容即 `frmVideoWindow`，四宫格 |
| 2 | 数据看板 | `DashboardWidget` | 动态插入 index 1 |
| 3 | 报警数据 | `AlarmListWidget` | 动态插入 index 2 |
| 4 | 智能识别 | `smartPage_` | 两张卡片：人员点名 / 设备盘点 |
| 5 | 调试设置 | `ui->pageSettings` | 5 个子标签 |
| 6 | 退出登录 | 无页面 | 按对象身份分派，走 `onLogoutRequested()` |

`pageRoll` 保留在 `.ui` 中但不再挂载；`btnData` / `btnConfig` 等历史按钮隐藏。

### 3.2 页面与弹窗清单

| 类别 | 名称 | 类/文件 | 模态与出口 |
|---|---|---|---|
| 页面 | 扫码登录页 | `LoginWidget` | `stackedWidget` 第 0 页；无边框、无卡片 |
| 页面 | 视频监控页 | `frmVideoWindow` | 四宫格 + 单路放大 |
| 页面 | 数据看板 | `DashboardWidget` | 2 s 定时刷新；导航隐藏时保留逻辑 |
| 页面 | 报警数据 | `AlarmListWidget` | 三 Tab、DB 全量历史 |
| 页面 | 智能识别 | `SmartRecognitionWidget` | 卡片只发信号 |
| 页面 | 调试设置 | `frmMain::initDebugPage()` | 5 个页签，各自独立滚动 |
| 页面 | 人员点名 | `RollCallWidget` | 装进 `Qt::WindowModal` 宿主 QDialog |
| 页面 | 设备盘点 | `EquipmentInventoryWidget` | 同上 |
| 页面 | 电子围栏 | `FenceManageWidget` | 围栏绘制/编辑的唯一入口 |
| 弹窗 | 施工详情 | `ConstructionDetailDialog` | `exec()`；紧凑框；可退出登录 |
| 弹窗 | 扫码窗格 | `QrScanDialog` | 登录：解出即返回；识别：冻结+确认 |
| 弹窗 | 流管理/编辑 | `StreamEditorDialog` / `StreamFormDialog` | 两级 `exec()`；工作副本 |
| 弹窗 | 报警详情 | `AlarmDetailDialog` | `exec()`；误报/确认/处置 |
| 弹窗 | 取证拍照 | `CaptureDialog` | 仅实时摄像头，禁相册 |
| 弹窗 | 拍照选图 | `PhotoSelectionDialog` | 点名/盘点共用 |
| 弹窗 | 识别结果 | `RecognitionResultDialog` / `CancellationResultDialog` / `EquipmentRecognitionDialog` | 后台线程识别后人工校正 |
| 弹窗 | ONVIF 搜索 | `OnvifScanDialog` | 设备选择并应用 |
| 确认 | 二次确认 | `QtHelper::askConfirm()` | 大按钮，默认落「取消」 |

### 3.3 导航与弹窗关系图

```text
main.cpp
└─ frmMain（唯一顶层窗，showFullScreen）
   ├─ LoginWidget ──扫码/测试登录──► onLoginSucceeded ──► startAllStreams
   │                                      ▲
   │                                      │ 退出登录
   │                                      ▼
   │                              onLogoutRequested ──► showLoginGate
   ├─ 顶部导航 6 项 ──► stackedWidget / 动态页
   ├─ sessionBadge ──► ConstructionDetailDialog::exec()
   │                    └─ 退出登录请求 ──► 调用方 onLogoutRequested()
   ├─ 智能识别卡片 ──► RollCallWidget / EquipmentInventoryWidget（WindowModal show）
   │                    └─ PhotoSelectionDialog ──► 结果 Dialog ──► 非模态任务详情
   ├─ 报警 ──► AlarmDetailDialog ──► CaptureDialog
   ├─ 视频页 ──► OnvifScanDialog ──► 应用选中摄像头
   └─ 调试设置 ──► StreamEditorDialog ──► StreamFormDialog ──► 落盘 + 重开受影响通道
```

---

## 4. 关键流程详细设计

### 4.1 登录门禁状态机

```text
启动
  │ showLoginGate()：hide(widgetTop)、hide(sessionBadge)、setCurrentWidget(login_)
  ▼
登录页（视频流未开、摄像头句柄 0）
  │ 扫码成功 / 测试登录成功 → loginSucceeded
  ▼
onLoginSucceeded()
  ├─ show(widgetTop)
  ├─ updateSessionBadge()（只显示负责人姓名）
  ├─ setCurrentWidget(pageMonitor)
  ├─ ui->btnMain->click()
  ├─ startAllStreams()（streamsRunning_ 幂等守卫）
  └─ FenceManager::reloadForTask + fenceManageWidget_->refresh()
  │
  │ btnExit / 施工详情里的退出登录
  ▼
onLogoutRequested()
  ├─ askConfirm() 大按钮二次确认，默认「取消」
  ├─ stopAllStreams()（两阶段，阻塞 GUI）
  ├─ AlarmManager::resetThrottles()
  ├─ ConstructionSession::logout()
  ├─ 收 toast / 报警角标
  ├─ FenceManager::reloadForTask("")
  └─ showLoginGate()
```

**不清**：DB 历史、围栏配置、WsClient 连接与待发上行队列、备份/关机定时器。重传报警仍携带产生时的施工归属；限流态必须清，否则重登后 2 s / 10 s 窗口内首条报警会被吞。

### 4.2 扫码交互

扫码只有一套实现 `QrScanDialog`，两个入口语义不同：

| 入口 | 行为 | 结束条件 |
|---|---|---|
| 登录页 `scan()` | 打开即实时扫描；解码线程 250 ms 限流；不冻结、不显示码内容、无确认键 | 解出即返回，`startLogin()` 成功则登录 |
| 智能识别 `openFullScanner()` | 打开即实时扫描；解出后冻结画面、显示码内容、多码可点选 | 点「确认」才收 |

- 取消关闭 ≠ 失败：`error` 为空时不发 `loginFailed`，避免日志出现"登录失败：（空）"假事故。
- 失败必须给中文原因，空列表与"设备打不开/文件读不到"不同形。
- 验扫码必须真摄像头对真码；假数据只能走「测试登录」，它与扫码共用同一条 `startLogin()`。

### 4.3 施工详情与退出登录

1. 右上角 `sessionBadge_` 显示负责人姓名，未登录整颗隐藏。
2. 点击进入 `ConstructionDetailDialog`，构造时读一次 `ConstructionSession::snapshot()`，之后不回查。
3. 字段按 `ConstructionInfo::fields()` 逐键渲染，协议加字段不用改 UI；值用 `FS_CARD=26` 加粗并同步设置 `QFont`（QSS 只改绘制不改 sizeHint，会截字）。
4. 值标签 `TextSelectableByMouse` + `wordWrap`，现场可照着抄电话号码。
5. 网格包在 `QScrollArea` 内并显式 `QtHelper::enableTouchScroll()`；框自身 `markTouchDialogCompact()` + `resize(760, 680)`，不套 88% 近全屏尺寸。
6. 底部两颗按钮分置两端：「退出登录」危险色在左，「关闭」次级色在右，中间留弹，避免误触替换。
7. 「退出登录」只置 `logoutRequested_=true` 并 `reject()`；真正登出由 `frmMain` 在 `exec()` 返回后执行。原因：登出还要弹确认框，套在详情框的模态循环里会形成两层模态，确认框被压在下面按不到。

### 4.4 报警查看与处置

```text
AlarmManager 信号
  → 300ms 防抖
  → 仅当页面 isVisible() 才查库重建当前 Tab
  → 用户点行内「详情」/双击（围栏 Tab 保留双击）
  → AlarmDetailDialog::exec()
      ├─ 误报标记 → 信号 → 调用方改库
      ├─ 单条确认 → 信号 → 调用方改库
      └─ 拍照取证 → CaptureDialog（仅实时摄像头）
```

- 报警数据页三个 Tab：类别报警 / 电子围栏 / 检测明细，数据全部来自 SQLite，可翻历史。
- 检索条一行：通道、类别、状态、负责人、施工 id 五个下拉 + 分页 + 清除筛选；**不做关键词输入框**（无虚拟键盘）。
- 一页 = 当前表一屏可显示行数，由 `pageSize()` 按 viewport 高度现算；命中数与当前页必须来自同一次 `buildFilterWhere`。
- 用户翻到 `page_ > 0` 后，新报警到达不许翻动正在读的页；「刷新」、切 Tab、改条件、回首页才重建。
- 报警详情"视频"行是尽力而为快照：片段在报警后 2 s 才落盘，刚报警立刻打开可能显示"未生成"；已按天/容量清理则显示"已清理"。
- 老报警无施工信息显示 `—`，详情补一句"该报警产生时未登录，无施工信息"，不回填。

### 4.5 点名与设备盘点

- 智能识别页两张 680×200 卡片，点击只 `emit rollCallRequested/equipmentRequested`，由 `frmMain` 把业务页装进 `Qt::WindowModal` 宿主 `QDialog` 并 `show()`。
- 不用 `exec()` 的原因：任务详情是非模态顶层窗口，应用级模态会把它一起锁死。宿主底部必须有 T1「关闭」钮：WindowModal 下原本唯一出口是 WM 装饰的 ×，约 24～28 px 且 QSS 管不到。
- 内层向导仍是模态嵌套：创建任务 → `PhotoSelectionDialog` → `RecognitionResultDialog`；设备盘点对应 `EquipmentRecognitionDialog(Registration/Cancellation)`。
- 自定义返回码 `done(2)` 表示"用户取消且任务已删"，外层据此只提示，不重复删除。
- 任务创建方向：去输入化，优先最近任务复用 / 扫码带入 / 预置模板，不再弹 `QInputDialog`。
- 识别线程：`QThread(this)` + Worker `moveToThread`；跨线程结构体先 `qRegisterMetaType`；`.cpp` 内定义 Worker 时文件尾必须 `#include "xxx.moc"`。
- 延时弹窗必须带上下文对象：`QTimer::singleShot(ms, &dialog, ...)`，否则关窗后回调捕获栈上成员会 SIGSEGV。

### 4.6 流管理与配置生效

```text
调试设置 → 视频流管理…
  → 快照四路 channelSourceId
  → StreamEditorDialog::exec()（编辑 video.sources 工作副本）
      → 点「编辑」 → StreamFormDialog::exec()
      → 确定：校验地址非空 → setVideoSource/removeVideoSource → cfg.save()
  → 取 touchedSourceIds()
  → 刷新通道下拉与功能按钮
  → 引用变了或流被改过的通道 → applyChannelConfigNow(ch) 整路重开
```

规则：

1. id 只读；改 id 等于换一条流、所有引用变悬空。新建/删除是唯一改变 id 集合的入口。
2. 删除前按 `videoSourceReferrerCount()` 提示"有几路正在引用"。
3. 地址为空当场拦下，不允许确定。
4. 列表每行只列「名称 + 编辑按钮」；完整地址/参数只在编辑弹窗里看，触屏不用悬停提示。
5. 列表样式必须带 `QListWidget{}` 选择器；行高 120 px，装得下 T1 编辑钮，避免文字重叠/按钮被裁。
6. 每路通道用「选流」下拉，不手填地址；悬空引用必须显示"（流 X 已不存在）"，让现场查配置而不是查摄像头。
7. 下拉连 `activated` 而不是 `currentIndexChanged`；灌值 `blockSignals`；handler 再判一次引用是否真的变了。
8. 模型按任务配，不按通道直接配；改阈值/类别只走 `applyModelParamsNow` / `applyTaskConfigNow`，改模型才整表重刷并重开引用通道。

---

## 5. 页面级详细设计

### 5.1 扫码登录页

**版面**（`login_widget.cpp:78-145`）：

```text
┌──────────────────────────────────────────────────────────┐
│                                                          │
│  IDGE（34 粗，强调色）       ┌──────────────────────┐      │
│  施工行为监测与分析          │ 扫码登录             │      │
│  （56 粗，主文字）           │ 96px 高 / 640px 宽   │      │
│  ━━━━━（6px 强调线）         ├──────────────────────┤      │
│                              │ 退出程序             │      │
│                              │ 96px 高 / 640px 宽   │      │
│                              └──────────────────────┘      │
└──────────────────────────────────────────────────────────┘
```

- 整页渐变底：`BG → PANEL`，左侧 logo，右侧按钮列宽 640 px、间距 32 px、外边距 96/80。
- 两颗按钮圆角 16、无边框，字号 `FS_PAGE=34`，hover/pressed 明确；所有色值经 `theme::color()`。
- 无卡片、无边框、无说明文字、无状态行、无摄像头预览。失败只写 `frmMain` 日志。
- 「测试登录」为隐蔽入口：点左侧 `IDGE` 字样触发，不做可见按钮，避免现场人员绕过扫码。
- 程序级出口只有「退出程序」→ `exitProgramRequested` → `frmMain::systemExit()` → `askConfirm()`。

### 5.2 主框架与顶部导航

- 无边框自绘标题栏；真全屏；`canMove=false`。
- 导航纯文字，`FS_NAV_TOUCH=26`，min-width 112 px；报警角标 `alarmBadge_` 是导航按钮的子控件，导航改版后必须按新尺寸重算 `move()`。
- `sessionBadge_` 只显示负责人姓名，未登录隐藏。
- 切页残像治理：`frmMain` 内放 1×1 透明 `ComposeAnchorWidget` 作合成锚点，让上屏路径永不切换；`currentChanged` 只做一次同步 `repaint()` + 一次异步 `update()`。移除锚点前必须确认板端 xcb/EGL 已修复路径切换 flush。
- 日志区自动跟随只在滚动条贴底 4 px 内生效；否则每秒一条报警会让手指滑不动。

### 5.3 视频监控页

- `frmVideoWindow` 四宫格 2×2 等分；每路 `PlayerWidget` 聚合 `GLVideoWidget` + OSD + `FenceOverlay` + 放大钮。
- 帧链：解码线程 `dup(RGBA fd)` → `RenderFrame` 经 `QueuedConnection` → `onFrameReady` 加锁换帧 → `paintGL` 里 `importRGBA → bindToTexture` → 双缓冲交换。
- 占位文案优先级单点定义：`未启用` → `视频待接入（未配置地址）` → `接入失败：<msg>` → `信号中断` → `正在接入…` → 出帧即隐藏。`statusChanged(ch,0)` 在 mp4 播完时如实报"信号中断"不是 bug；右上角 FPS 在 EOF 后是陈旧值，不能当流存活证据。
- 围栏只显示不绘制，绘制/编辑统一在「电子围栏」管理页；`contentRect()` 是画面几何唯一真值，渲染与围栏映射共用。
- 放大钮 T4 64×64，内联 QSS 必须显式 `padding:0`，否则全局按钮 padding 会吃掉字形宽度导致截字。
- 右侧「最近报警」取内存窗口最近 20 条，点击弹 `AlarmDetailDialog`。

### 5.4 数据看板

- 统计卡片 + `/proc` CPU/内存/温度 + 类别排行条。
- 2 s 定时刷新；页面不可见时不刷新不重建。
- 导航虽隐藏但逻辑保留，勿顺手删除。

### 5.5 报警数据页

- 三 Tab：类别报警（7 列，末列操作）/ 电子围栏（7 列，末列操作）/ 检测明细（5 列）。
- 检索条一行：5 个下拉 + 分页条 + 清除筛选；表头点击菜单读的是同一份 DAO facet 状态，不另建状态源。
- 围栏 Tab 的筛选靠 `isFenceAlarm`（`alarmType` 前缀 `fence`），`fence_in/fence_out` 与老数据裸 `fence` 都要落进同一 Tab；第 4 列按 `fence_out` 显示「离岗」，其余显示「闯入禁区」。
- 围栏 Tab 行内「详情」按钮在末列，触屏不依赖双击；双击保留。
- 跳页靠点选：「第 N / M 页」是按钮，菜单给首页/末页、±10/±100、附近 3 页。

### 5.6 智能识别页

- 只保留两张卡片：人员点名 / 设备盘点；点击只发信号。
- 二维码/OCR 取流对话框代码保留但入口撤掉，避免与登录扫码器抢 `/dev/video22`。
- 取流用 `FFmpegVideoDecoder(nullptr, InferenceMode::PreviewOnly)`：只要一帧给 ZBar / PPOCR，不加载 YOLO 级联，NPU 零占用。
- 扫码收尾顺序硬约束：先断扫描回调 → `decoder->stop()` join → `sendPostedEvents(&dialog, QEvent::MetaCall)`，否则对话框栈上成员会被野指针解引用。

### 5.7 调试设置页

5 个子标签，各自带独立 `QScrollArea`：

| 页签 | 内容 |
|---|---|
| 通道与检测 | 系统信息 / 视频通道 / 检测配置 / 报警配置；顶部常驻亮/暗主题切换 |
| 模型 | 模型管理 / 模型库；任务模型表 4 列：任务 / 模型 / 报警类别 / 置信度 |
| 报警规则 | 电子围栏 / 登高守护 |
| 服务链路 | 报警上报 WebSocket / Pad WS 服务端 / Pad HTTP 服务端 |
| 运行日志 | 带颜色分类的 `textBrowserLog` |

- 分组框一律通过 `settingsTabLayout(页签号)->insertWidget(count()-1, ...)` 加入；直接 `addWidget` 到 `pageSettings` 会钉在滚动区之外。
- 可见文案只写"这个口/这个地址做什么"，不写协议条款号。
- 亮/暗切换立即生效：`theme::setMode()` → 写 `data/ui_theme.ini` → `initStyle()` 重生成 QSS → `rethemeWidgets(nullptr)`；按需新建弹窗由 Show 过滤器补换肤。
- 保存类控件统一 `theme::mainButton()`（T1 82 px），不要误用 `miniButton()`（T3 58 px，实测仅 5.4 mm，低于手套下限）。

### 5.8 施工详情弹窗

见 4.3。紧凑框、字段滚动区、底部左右分置两钮、值可选中复制。

### 5.9 流管理与编辑弹窗

见 4.6。两级弹窗、工作副本、id 只读、删除引用计数提示、空地址拦截、关闭后按 `touchedSourceIds()` 重开通道。

### 5.10 电子围栏管理页

- 画布 `FenceCanvas` 发 `regionsEdited()`，由管理页统一落库；支持草稿/应用/停用/另存。
- 顶点存归一化坐标，窗口尺寸变化不再导致像素漂移。
- `renderFenceFrame()` 生成 1280×720 合成 PNG 到 `<媒体根>/fence-frames/<fenceId>/v<n>.png`；`renderFenceImage()` 仅用于管理页草稿预览、不落盘。
- 离屏出图要求 `QGuiApplication + offscreen`；`QCoreApplication` 下首次 `drawText` 会段错误。

---

## 6. 交互规范

### 6.1 统一触屏弹窗策略

由 `QtHelper::installTouchDialogPolicy()` 在 `main.cpp:177` 安装，覆盖所有 `QDialog` 与静态版 `QMessageBox` / `QFileDialog` / `QInputDialog`。

| 维度 | 规则 |
|---|---|
| 尺寸 | 触发屏 `availableGeometry()` 的 88%，范围 1000×660～1600×1000，高度另扣 50 px 标题栏预留；`setFixedSize` 锁死 |
| 紧凑例外 | `markTouchDialogCompact()` 标记后不套 88%、不锁尺寸，由框自己 `resize`（如施工详情） |
| 边框 | `CustomizeWindowHint \| FramelessWindowHint`，清掉 Min/Max/Close/SystemMenu/ContextHelp |
| 退出 | 吞 Esc；`spontaneous` 的 `Close`（WM ×、Alt+F4）一律 `ignore()`；程序内部 `close()` 放行以保留收尾 |
| 脏数据 | 只接用户动作信号（edited/activated/clicked/valueChanged 等）置脏；关闭类按钮先过 `askConfirm()`，默认「取消」 |
| 无按钮框 | 若一颗有文字按钮都没有，补一颗大号「关闭」 |
| 确认异步 | 确认动作异步投递，不在事件过滤器里开嵌套模态循环 |
| 命名避坑 | 新弹窗不要给「确定/保存」类按钮起"取消/关闭/退出/返回/放弃"字样，否则会被二次确认接管 |

`QEvent::Polish` 里改 flags 不打断 `exec()`；Show 里只做兜底，`setWindowFlags` 会连带 hide，必须补一次 `show()`。

### 6.2 按钮与文案

- 界面文案一律中文。标准按钮必须显式改写：`qt_zh_CN.qm` 没译 `QPlatformTheme` 上下文，`QMessageBox` / `QDialogButtonBox` 默认仍是英文。
- 新增"是/否"询问一律走 `askConfirm()`（确定 / 取消），不要裸用 `QMessageBox::question`。
- 成对"确认/取消"：确认在左、取消在右。标准框由 Qt 按 `ButtonRole` 排版；手搭 `QHBoxLayout` 必须自己按 `addWidget(确认)` → `addWidget(取消)`。
- 施工详情的「退出登录」与「关闭」刻意分置两端，中间留弹，防止顺手误触。

### 6.3 滚动与手势

- `QtHelper::enableTouchScroll(QAbstractScrollArea*)` 挂在 **viewport**，不是 area 上；先 `grabGesture` 后 `setScrollerProperties`。
- 手势用 `LeftMouseButtonGesture`：X11 下手指是合成鼠标事件，`TouchGesture` 收不到。
- 四档参数：`DragStartDistance=0.007`（≈26 px，tap/drag 分界）、`AxisLockThreshold=0.6`、两端 `OvershootAlwaysOff`、`FrameRate=Fps30`。
- 挂载时机：`frmMain` 构造最后一行做全量扫描；运行期新建的框（通道模型选择、OCR 结果、流编辑列表/表单、施工详情字段区）必须在创建处各补一行显式调用。
- 已知取舍：QScroller 接管 viewport 左键拖动后，日志与 OCR 结果框不能按住拖选文字复制。无虚拟键盘，可接受。

### 6.4 模态层级

| 场景 | 策略 | 原因 |
|---|---|---|
| 业务任务列表（点名/盘点） | `show()` + `Qt::WindowModal` 宿主 QDialog | 任务详情是非模态顶层窗口，应用级模态会锁死它 |
| 业务向导内层 | `exec()` 模态 | 步骤结果必须同步回传 |
| 流管理/报警详情/ONVIF | `exec()` 栈对象 | 生命周期短、结果同步 |
| 登出确认 | 调用方在详情框 `exec()` 返回后再弹 | 避免两层模态把确认框压在下面 |
| 关闭类按钮 | `askConfirm()` 异步投递 | 避免在事件过滤器里开嵌套循环 |

### 6.5 无键盘交互

- 检索：下拉 + 表头菜单，不做输入框。
- 跳页：按钮 + 菜单，不做页码输入。
- 建任务：模板/最近任务/扫码带入，不弹 `QInputDialog`。
- 日期：不做日历控件，查询恒不限时间；`AlarmFilter` 的 `startTime/endTime` 保留为 DAO 现成接口。
- 长文本值可选中，但触屏上的"复制"无出口；现场用途是照着抄。

---

## 7. 视觉设计规范

### 7.1 主题

- 默认亮色，暗色保留给夜间/弱光；偏好写 `data/ui_theme.ini`（`mode=light|dark`）。
- `theme.h` 中的颜色常量都是 **dark 令牌值**。禁止 `.arg(theme::BG)` 直接拼进 QSS；必须经 `theme::color()` / `theme::onColor()` 或构造器。
- `theme::normalizeStyleSheet()` 做「两套主题色 → 中性 token → 当前主题色」幂等替换；全局 QSS 由 `adaptStyleSheet()` 归一化，内联样式由 `rethemeWidgets()` 归一化。
- `onColor()` 只看 dark 档底色亮度（阈值 0.18）决定返回 `TEXT` 还是 `ONSOLID`，返回令牌而非实色，保证切主题后仍被重渲染。

### 7.2 色板（dark 令牌值）

> 2026-12-18 app-main 对齐批次：整套色板换成 Pad 端 `app-main` 的 MD3 明暗双色体系
> （night 灰蓝底 + `#9FC6FF` 浅蓝强调 / light `#155EEF`），边框改用 app-main 柔 outline，
> 不再保留 11-27 强光提亮档（用户裁决）。顶栏骨架同步：胶囊 tonal 导航 + 角标胶囊。

| 语义 | 令牌 | dark 值 | 用途 |
|---|---|---|---|
| 页面背景 | `BG` | `#0B0E12` | MD3 night surface 底 |
| 面板/卡片 | `PANEL` | `#1A2028` | 容器底（surfaceContainer） |
| 输入底 | `FIELD` | `#151A21` | 叶子输入件（surfaceLow） |
| 边框 | `BORDER` | `#6F7A89` | outline（亮档 `#94A3B8`，随 app-main 柔边框） |
| 交替/悬停 | `ALT` / `HOVER` | `#222932` / `#2B333E` | 表格交替行、悬停；亮档 HOVER=`#DBEAFE` 兼作 tonal 胶囊底 |
| 强调 | `ACCENT` | `#9FC6FF` | 选中/高亮/进度（亮档 `#155EEF`） |
| 主文字 | `TEXT` | `#F2F5F9` | onSurface |
| 次文字 | `TEXT_MUTED` | `#96A1B1` | 提示、字段标签 |
| 危险/成功/警告/已办结 | `DANGER` / `SUCCESS` / `WARNING` / `INFO` | `#FF6B6B` / `#63D6A6` / `#FFB86B` / `#7DB2FF` | 报警与状态 |
| 次级按钮 | `BTN_SECONDARY` | `#0B3B70` | 关闭、取消等（primaryContainer 深海军蓝，前景走 TEXT） |
| 交互态 | `BTN_SECONDARY_HOVER` / `SKY` / `SKY_PRESSED` / `DANGER_PRESSED` / `SUCCESS_HOVER` | `#1E5FA8` / `#BFD9FF` / `#7FA8E8` / `#C42B34` / `#8FE0BC` | hover/pressed |
| 彩底前景 | `ONSOLID` | dark `#00315F` / light `#FBFDFF` | 实心色块上的文字 |

亮色映射见 `theme.cpp` 的 `kColors[]`；新增色值必须两套主题同时登记，不能跨主题同色不同义。

圆角档（同批次）：按钮 10px、输入件/分组框/卡片 12px、缩略图 8px、导航胶囊 999px。

### 7.3 字阶

| 令牌 | px | 用途 |
|---|---:|---|
| `FS_BADGE` | 20 | 角标 |
| `FS_HINT` | 21 | 提示 |
| `FS_NAV` | 22 | 导航标题 |
| `FS_BODY` | 24 | 正文基础（`setFont(24)`） |
| `FS_CARD` | 26 | 卡片/分组标题/施工详情值 |
| `FS_PAGE` | 34 | 页面标题/登录按钮 |
| `FS_KPI` | 40 | KPI 大数字 |
| `FS_NAV_TOUCH` | 26 | 去 icon 后的导航专用 |
| 登录品牌 | 56 | 仅登录落地页专用，别处不要照抄 |

口径：**"按钮小"的解法是长命中区，不是长字号。** 动字号必然引发截字，需用 `IDGE_TEXTDUMP` 重验全部可见控件。

### 7.4 触屏命中区

| 档 | 总高/尺寸 | 常量 | 用途 |
|---|---|---|---|
| T0 一级动作 | 106 px | `TOUCH_PRIMARY_MIN_H=88` + padding/border | 卡片、确认框主钮；确认框按钮宽 220 |
| T1 主操作 | 82 px | `TOUCH_MAIN_MIN_H=64` / `TOUCH_MAIN_H=82` | 导航、页级按钮、弹窗关闭 |
| T2 输入件 | 64 px | `TOUCH_FIELD_MIN_H=50` / `TOUCH_FIELD_H=64` | 输入框、下拉、整颗 CheckBox |
| T3 表格内 | 58 px | `TOUCH_ROW_MIN_H=40` | 行内次级钮 |
| T4 图标钮 | 64×64 | `TOUCH_ICON_BTN` | 放大钮等纯图标 |
| 指示器 | 52×52 | — | CheckBox/RadioButton/Menu |
| 步进钮 | 宽 44 | — | SpinBox 上下钮 |
| 滚动条 | 厚 26 | — | QScrollBar |
| 表格行 | 80 px | `TOUCH_TABLE_ROW` | `setDefaultSectionSize` |

`QSS min-height` 不含 padding/border：总高 = `min-height + 2×padding_v + 2×border`。T1/T3 的唯一判据：**按钮在不在表格行里**。

### 7.5 QSS 与样式纪律

1. `QtHelper::getStyle()` 用 `stream >> line` 逐 token 读取，多 token 值（`border:1px solid #...`）会被拆行并吃掉该规则剩余声明。尺寸类声明一律单 token，拆成 `padding-top/left/bottom/right`，多 token 行放规则末尾。
2. QSS 首行必须保持 `QPalette{background:#RRGGBB;}`，代码用 `qss.mid(20,7)` 提取背景色。
3. `qss.qrc` 必须走普通 `qt5_add_resources`，不走 big_resources，否则改 CSS 不触发 rcc。
4. 容器用 `theme::panel()`（带 `QGroupBox{}` 选择器、无 min-height），叶子输入件才用 `theme::field()`。裸声明的 `min-height` 会顺父子链漏下去并改写 `minimumSize`。
5. 表格行高 CSS 管不到，只能代码 `verticalHeader()->setDefaultSectionSize(theme::TOUCH_TABLE_ROW)`。
6. `QComboBox` 弹层行高 QSS 管不到，统一 `theme::makeComboTouch(combo, rowH)` 装 delegate 并吞滚轮；否则 20 项下拉首项会被顶出屏，滚动还会误改配置并落盘。
7. `QComboBox::drop-down` 的 `width` 只是箭头视觉宽度，整颗 combo 都是命中区，不要照旧笔记再加宽。
8. `setCellWidget` 的容器必须 `setFixedHeight(行高)`，且行高与容器高同源常量（如 `kTaskRowH`），否则按钮下半截被裁。
9. `QGroupBox` 标题区留 `GROUPBOX_TITLE_MARGIN=56`，与 checkable 指示器的 52 px 同源。
10. 皮肤 PNG 必须入库：根 `.gitignore` 忽略 `*.png`，靠三条显式豁免放行；漏掉会在 rcc 阶段直接构建失败。

---

## 8. 组件与模式库

| 组件/API | 位置 | 使用约定 |
|---|---|---|
| `theme::*` | `src/ui/core/theme.h` | 色/字/尺寸唯一事实源；禁止硬编码色值字号 |
| `theme::text/chip/field/panel/miniButton/mainButton` | `theme.h:126-168` | 文字、胶囊、输入、容器、行内钮、页级钮 |
| `theme::makeComboTouch` | `theme.h:182` | 所有需要触屏行高的 QComboBox 都要装 |
| `QtHelper::installTouchDialogPolicy` | `qthelper.h:224` | `main.cpp` 进程级一次，早于任何 QDialog |
| `QtHelper::markTouchDialogCompact` | `qthelper.h:232` | 信息类小框构造期调用，首次 Show 前 |
| `QtHelper::askConfirm` | `qthelper.h` | 所有危险动作与脏数据关闭 |
| `QtHelper::enableScroll/all` | `qthelper.h` | 动态创建的滚动区显式补挂 |
| `QtHelper::setFramelessForm` | `qthelper.h:358` | 设 `canMove` 属性，交给 AppInit 拖动 |
| `QrScanDialog::scan/openFullScanner` | `widgets/qr_scan_dialog.h` | 全程序唯一扫码窗格 |
| `QtHelper::initTableView` | `qthelper.cpp:2232` | 行高、整行单选、不 elide、表头不可排序 |
| `CaptureButton` | `widgets/capture_button.h` | 88×88 圆形快门，header-only |
| `AppInit` | `core/appinit.h` | 全局事件过滤器，按 `canMove` 拖动；状态 static，同一时刻只能拖一个窗体 |

---

## 9. 数据与状态设计

| 状态 | 持有者 | 生命周期 | UI 表现 |
|---|---|---|---|
| 施工会话 | `ConstructionSession` | 登录 → 退出登录 | `sessionBadge_`（仅姓名）、施工详情 |
| 四路流运行 | `frmMain::streamsRunning_` | 登录后开流，退出前停流 | 视频占位文案/FPS/OSD |
| 报警限流 | `AlarmManager` 内存 map | 退出登录 `resetThrottles()` | 不清会吞重登后的首条报警 |
| 报警历史 | SQLite | 跨会话 | 报警数据页全量查询 |
| 视频流注册表 | `ConfigManager` / `video.sources[]` | 磁盘 | 流管理工作副本 + touched 重开 |
| 通道引用 | `channelSourceId` | 磁盘 | 选流下拉；悬空项显式提示 |
| 围栏 | `FenceManager` | 配置态，不随退出登录清 | 管理页编辑，视频页只显示 |
| 主题偏好 | `data/ui_theme.ini` | 跨进程 | 设置页两颗互斥大钮 |
| 待发上行队列 | `WsClient` | 不清 | 重传携带产生时的施工归属 |

### 9.1 配置写入纪律

- `ConfigManager::save()` 是持锁整份 JSON 截断重写，非原子。
- 初值灌入控件必须 `blockSignals` 包裹。
- handler 第一句比较现值/新值；选流下拉连 `activated`，再判一次引用是否真的变了。
- "改完就生效"只有一个出口：`applyModelParamsNow(libId)` → `modelParamUsers(libId)` → `pushSlotParamsToChannel(ch)` → `FFmpegVideoDecoder::updateSlotParams()`；失败才退回整路重开。
- 改模型才调 `refreshTaskConfigTable()`；改阈值/类别不调，因为它首句 `reg.rescan()` 会在 GUI 线程逐模型 sha256。

---

## 10. 异常与边界设计

| 场景 | UI 表现 | 设计意图 |
|---|---|---|
| 扫码用户主动取消 | 静默返回，不发 `loginFailed` | 避免假事故日志 |
| 扫码失败/设备打不开 | 中文原因进日志与确认提示 | 现场排障 |
| 测试数据文件找不到 | 列出每个尝试过的路径 | 不静默、不崩 |
| 流地址为空 | 编辑框当场拦下确定 | 不让界面空、配置旧 |
| 流 id 悬空 | 下拉显示"（流 X 已不存在）" | 让现场查配置而不是查摄像头 |
| 老报警无施工信息 | 显示 `—` + 说明 | 不回填、不伪造 |
| 报警片段未生成/已清理 | 详情"视频"行显示"未生成"/"已清理" | 如实反映快照 |
| 视频未启用/无地址/接入失败/信号中断 | 占位文案按固定优先级显示 | 一眼定位死在哪一环 |
| 页面不可见 | 报警表零 SQL、看板不刷新 | 性能与不打扰用户 |
| 新报警到达且用户已翻页 | 不翻动当前页 | 避免读过的行重复出现 |
| 切页残像 | 合成锚点 + 一次同步重绘 | 上屏路径不切换 |
| 无虚拟键盘 | 所有输入改点选/模板 | 现场可用性 |
| 双屏调试 | 启动前把指针 warp 到 (900,600) | 全屏落在光标所在屏 |

---

## 11. 验证与验收

### 11.1 自动化探针

| 探针 | 用法 | 看什么 |
|---|---|---|
| `IDGE_TOUCHDUMP=1` | `IDGE_TOUCHDUMP=1 ./run.sh` | `[TOUCH]` / `[TOUCH_ROW]` / `cellbox`；命中区、行高、setCellWidget 容器 |
| `IDGE_TEXTDUMP=1` | 同上，可与 TOUCHDUMP 同开 | `[TEXT] need/avail`；`need > avail` 即截字 |
| `IDGE_PERF=1` | 性能验证 | `paintGL` 间隔尖峰、paints/s、VmRSS |

### 11.2 离屏出图工具

均为 `QT_QPA_PLATFORM=offscreen`，且必须有 `QGuiApplication`：

| 工具 | 命令 | 验证点 |
|---|---|---|
| `geofence_shots` | `QT_QPA_PLATFORM=offscreen ./build/build_rk3588_linux/geofence_shots <目录> <底图.jpg>` | 真 `FenceCanvas` 合成、判定与落库 |
| `stream_editor_shot` | `... stream_editor_shot <前缀.png>` | 管理列表 + 编辑弹窗两图；走真实触屏弹窗策略 |
| `session_detail_shot` | `... session_detail_shot <出图.png>` | 故意超长字段下滚动区不截断 |

CMake 目标必须同时链接 `src/ui/core/theme.cpp`，否则 `theme::color/mode/normalizeStyleSheet` 未定义。

### 11.3 验收清单

- [ ] 登录页未登录时 `/dev/video*` 句柄为 0，CPU 0%，`alarms` 表 60 s 不增。
- [ ] 扫码/测试登录 → 主界面 → 退出登录 → 再登录，日志中 `decoder pacer ch` 恰好 4+4 行。
- [ ] 右上姓名可点开施工详情，长字段可滚动，底部两钮不被截。
- [ ] 施工详情「退出登录」返回后确认框可见、可点，无两层模态遮挡。
- [ ] 所有 QDialog 无 WM 三钮，Esc 与 Alt+F4 无效，脏数据关闭先确认且默认「取消」。
- [ ] `IDGE_TEXTDUMP=1` 切遍 5 个页面，`[TEXT]` 命中为 0。
- [ ] `IDGE_TOUCHDUMP=1` 下按钮命中区符合 T0～T4，表格行 80 px，`cellbox` 高度等于行高。
- [ ] 报警数据页翻到第 2 页后新报警到达，当前页不跳；点「刷新」才重建。
- [ ] 流管理删掉被引用的流时有引用数提示；空地址不能确定；关闭后受影响通道重开。
- [ ] 主题亮/暗切换后立即生效，新建弹窗也跟随当前主题。
- [ ] `xprop` 中有 `_NET_WM_STATE_FULLSCREEN`，`xwininfo` 报 1920×1200+0+0。
- [ ] QScroller 滑动后单点仍能触发按钮；日志区贴底跟随、上翻不被拽回。
- [ ] 现场未验项：真码举到 CSI 摄像头前能否 1～2 s 解出（取决于码尺寸与光照）。

---

## 12. 新增界面的标准做法

1. **页面**：代码创建控件 + `stackedWidget->insertWidget/addWidget`，在 `widgetTop` 加文本导航按钮并在 `buttonClick()` 加文本分支；不要手改 `.ui`。
2. **弹窗**：栈上 `QDialog` + `exec()`；构造期按需要处理 `markTouchDialogCompact()`、`enableTouchScroll()`；显示前不要忘了主题策略已全局安装。
3. **服务**：构造只做 UI，服务经 `setService(svc)` / `setServices(eq, rc)` 注入；所有权在 `frmMain`。顺序：先 `initRollCallService()` 再 `initEquipmentService()`。
4. **后台线程**：`QThread(this)` + Worker `moveToThread`；结构体先 `qRegisterMetaType`；`.cpp` 内 Worker 尾部 `#include "xxx.moc"`。
5. **样式**：色/字/尺寸只引用 `theme::`；容器用 `panel()`，叶子用 `field()`；组合下拉用 `makeComboTouch()`。
6. **滚动**：运行期新建的滚动区必须显式 `enableTouchScroll()`。
7. **文案**：中文；确认/取消成对时确认在左；危险动作走 `askConfirm()`。
8. **验证**：`IDGE_TOUCHDUMP` + `IDGE_TEXTDUMP` 过一遍；必要时补一个 offscreen 出图目标（同时链接 `theme.cpp`）。

---

## 13. 权威来源索引

| 主题 | 文件 |
|---|---|
| 启动顺序与生命周期 | `src/main.cpp` |
| 主窗装配与导航 | `src/ui/mainwindow/frmmain.h/.cpp/.ui`、`src/ui/README.md` |
| 登录门禁 | `src/ui/pages/login_widget.h/.cpp`、`src/business/session/README.md` |
| 扫码与二维码 | `src/ui/widgets/qr_scan_dialog.h/.cpp`、`src/ai/recognition/README.md` |
| 触屏弹窗策略 | `src/ui/core/qthelper.h/.cpp`、`src/ui/core/README.md` |
| 设计令牌 | `src/ui/core/theme.h/.cpp`、`src/ui/core/qss/blacksoft.css` |
| 控件与报警 | `src/ui/widgets/README.md`、`src/ui/widgets/*.h/.cpp` |
| 流编辑 | `src/ui/dialogs/stream_editor_dialog.h/.cpp`、`src/ui/README.md` |
| 围栏 | `src/business/geofence/README.md`、`src/ui/widgets/fence_manage_widget.*` |
| 离屏出图 | `tools/geofence_shots/main.cpp`、`tools/stream_editor_shot/main.cpp`、`tools/session_detail_shot/main.cpp`、`CMakeLists.txt` |

> 口径优先级：`theme.h` / `core/README.md` / `form/README.md` / `widgets/README.md` / `agent.md` 的落地记录 > `.codebuddy/brain/` 中的讨论稿。历史 README（如根 `README.md` 的旧页面速览）与新文档冲突时，以本文引用的最新源码与分域 README 为准。
