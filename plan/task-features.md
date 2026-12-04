# 视频流功能与任务模型设计说明（供确认）

> 本文档是本轮「按视频流开启功能 + 按任务配模型」改造的独立说明，供产品/现场确认各任务的
> 主要功能与边界。涉及配置键、运行时解析与界面布局三处改动。

---

## 1. 背景与目标

改造前，系统的「能力」是**把一堆模型直接挂到通道上**：一条通道挂哪些模型就跑哪些检测，
报警类别写在每个模型上（`video.models[<id>].alarm_class`）。这带来三个问题：

1. 同一只摄像头被多路通道引用时，各通道可以各挂不同的模型——"改一处漏三处"。
2. 报警类别跟着模型走，同一个火模型既要当「明火监测」的报警源、又要当「动火看护」的触发源，
   边界含糊、现场配置容易出错。
3. 模型与功能没有一一对应，"这个功能用了哪个模型"要翻多处才能对上。

改造后拆成三层，职责各归各的键：

| 层 | 键 | 含义 |
|---|---|---|
| 任务（功能）定义 | `video.tasks[<任务>]` | 每个任务绑定**一个模型** + 可选报警类别 |
| 流开启哪些功能 | `video.sources[].features` | 每条视频流独立勾选开启哪些任务 |
| 通道引用流 | `video.channels[].source_id` | 通道不再写模型，能力由引用的流决定 |

一条通道最终跑哪些模型 = 其引用流的 `features` 逐个经 `tasks` 展开、同模型去重。

---

## 2. 五个内建任务

任务 id 是配置里的稳定英文键，中文名仅用于界面展示。

| 任务 id | 中文名 | 类型 | 默认绑定模型 | 报警类别（可配） | 产出报警 |
|---|---|---|---|---|---|
| `ppe` | 安全着装 | 普通检测 | `yolo11n-ppe` | `un_helmet`（可多选） | `detection` |
| `smoking` | 吸烟行为 | 普通检测 | `yolo11n-cigarette` | `cigarette` | `detection` |
| `fire` | 明火监测 | 普通检测 | `yolo11n-fire` | `fire,smoke` | `detection` |
| `ladder_guard` | 登高看护 | 规则 | `yolo11n-ladder` | 无（"—"） | `ladder_no_spotter` |
| `fire_guard` | 动火看护 | 规则 | `yolo11n-fire` | 无（"—"） | `fire_no_watcher` |

两个规则任务（登高看护 / 动火看护）**不产普通检测报警**，报警类别列显示 "—"；
它们依赖 `ppe`（安全着装）提供**人员框**——同一流上没开 `ppe` 时，看护规则无法激活
（详见 §6 与 §7）。

---

## 3. 配置结构（schema 变更）

```jsonc
"video": {
  "sources": [
    { "id": "demo-mp4", "type": "file", "url": "assets/test/192.mp4",
      "features": ["ppe"] }                       // 该流开启的任务
  ],
  "tasks": {
    "ppe":         { "model": "yolo11n-ppe",       "alarm_class": "un_helmet" },
    "smoking":     { "model": "yolo11n-cigarette", "alarm_class": "cigarette" },
    "fire":        { "model": "yolo11n-fire",      "alarm_class": "fire,smoke" },
    "ladder_guard":{ "model": "yolo11n-ladder" },                      // 无报警类别
    "fire_guard":  { "model": "yolo11n-fire" }                         // 无报警类别
  },
  "models": {                                      // 仅存备注/标签覆盖/每模型置信度
    "yolo11n-ppe": { "note": "PPE安全装备检测" }
  },
  "channels": [
    { "channel": 0, "source_id": "demo-mp4", "note": "东门", "enabled": true }
  ]
}
```

变更要点：

- 新增 `video.tasks`（任务 → 模型 + 报警类别）。
- 新增 `video.sources[].features`（流 → 开启任务列表）。
- `video.channels[].models` 只对**内联通道**（无 `source_id`）保留；引用注册表的通道不再写模型。
- `video.models[].alarm_class` 迁移到 `tasks[].alarm_class`；`video.models` 仍保留
  `note`/`label`/`conf_threshold`（置信度回落链不变）。

启动迁移 `ConfigManager::migrateTaskSchema()` 会把老配置自动改写（按模型目录名猜任务归属，
`yolo11n-fire` 会同时归到 `fire` 与 `fire_guard`）；幂等，`tasks` 段一旦存在即跳过。

---

## 4. 按视频流开启功能（`sources[].features`）

- **开启功能配置放在「通道与检测」页的通道设置里**：每条通道行有「功能 N」入口，
  点开即勾选该通道引用流的五个任务。视频流管理界面只维护流的取流参数，不再提供勾选。
- 功能开关变更属于"槽位可能增删"的改动：保存后对该流的所有引用通道整路重开。
- 同一条流被多路引用时，这些通道的能力**一致**（都来自这条流的 `features`），
  从根上消除"同一摄像头各通道模型不同"的漂移。

---

## 5. 按任务配模型（`tasks`）

- **「模型」页新增「任务模型」表**，一行一个任务：`任务 / 模型 / 报警类别 / 置信度`。
  - 模型：库内模型下拉；改模型只影响该任务（以及开启它的流），并整路重开。
  - 报警类别：仅三个检测任务可点开多选；规则任务显示 "—"。
  - 置信度：该任务绑定模型的每模型置信度覆盖（回落链不变）。
- 模型更新（导入/回滚/删除）时，只影响**绑定了该模型的任务**；其他任务不受牵连。

---

## 6. 明火监测 vs 动火看护：火的判定逻辑与边界

这是本次最需要澄清的一对。两者**共用同一个火模型**（`yolo11n-fire`），但产出完全不同的报警：

| | 明火监测 `fire` | 动火看护 `fire_guard` |
|---|---|---|
| 任务类型 | 普通检测 | 规则 |
| 判定来源 | 槽位模型检出 `fire`/`smoke` 且报警类别命中 | `fireguard::Tracker` 状态机（明火在场 + 人数不足） |
| 报警类型 | `detection`（className = `fire`/`smoke`） | `fire_no_watcher`（className 固定） |
| 报警含义 | **"发现了明火/烟雾"** | **"动火作业现场没人监护"** |
| 报警类别配置 | 需要（`fire,smoke`） | 不需要（"—"） |
| 激活前提 | 流开启 `fire` 任务 | 流开启 `fire_guard` + 同时有人员检测（`ppe`） |

**边界表述**：

- 「明火监测」回答的是**"有没有火"**：只要火模型检出 `fire`/`smoke`，就报一条普通检测报警，
  语义是"现场出现明火/烟雾这个隐患"。
- 「动火看护」回答的是**"动火作业时有没有人看着"**：它把火模型的检出当**触发源**（而不是
  报警本身），再结合人员框判断"明火在场且现场人数 `< minPersons`（默认 2）持续超过宽限期"，
  才报 `fire_no_watcher`。**它不是"见到火就报"，而是"有火且没人看护才报"**。
- 二者可同时开启、互不干扰：同一火模型槽位，`fire` 任务给它的报警类别是 `fire/smoke`
  （产普通检测报警），`fire_guard` 任务则把它当触发源喂给状态机（产 `fire_no_watcher`）。
  代码里 `ModelRegistry::resolveChannelSlots()` 按"任务 → 模型"去重、报警类别取并集，保证
  只有一个火模型槽位，两条链路各取所需。

> 与登高看护同理：`ladder_guard` 也是规则任务，报 `ladder_no_spotter`（梯上有人、梯下无人扶），
> 不把"见到梯子"当报警。

---

## 7. 各任务主要功能详述

### 7.1 安全着装 `ppe`
- 用 `yolo11n-ppe` 检测 `person`（人员）、`helmet/vest/workWear`（合规）、`un_helmet` 等（违规）。
- 报警类别默认 `un_helmet`：检出未戴安全帽即报 `detection`。可多选其他违规类。

### 7.2 吸烟行为 `smoking`
- 用 `yolo11n-cigarette` 检测吸烟动作，报警类别 `cigarette`，报 `detection`。

### 7.3 明火监测 `fire`
- 用 `yolo11n-fire` 检测 `fire/smoke`，报警类别 `fire,smoke`，报 `detection`（"发现明火/烟雾"）。

### 7.4 登高看护 `ladder_guard`（规则）
- 需要同流同时有**梯子模型**（`yolo11n-ladder`）与**人员模型**（`ppe`）。
- 判据：梯上有人（攀爬者）且梯下无人扶梯，持续超过宽限期 → `ladder_no_spotter`。
- 有扶梯人连续在场 `clearSeconds` 后消警；梯子丢失超过 `lostSeconds` 状态机销毁。

### 7.5 动火看护 `fire_guard`（规则）
- 需要同流同时有**火模型**（`yolo11n-fire`）与**人员模型**（`ppe`）。
- 判据：明火在场且现场人数 `< minPersons`（默认 2，即作业人 + 监火人）持续 `graceSeconds` → `fire_no_watcher`。
- 人数连续达标 `clearSeconds` 消警；明火消失超过 `lostSeconds` 回 `Idle`。

> 依赖提示：登高看护/动火看护都要人员框，所以同一流上建议**同时开启「安全着装」**；
> 只开看护不开 `ppe` 时，看护因缺人员框不激活（与改造前行为一致）。

---

## 8. 界面布局变更

- 「界面主题」与「系统信息」两个分组移到「通道与检测」页签**最底部**（不占首屏）。
- 通道行为「选流 + 备注 + 启用 + 功能 N + 清空」，开启功能从视频流管理移到这里。
- 视频流管理弹窗加宽、高度不变，列表每行只列「名称 + 编辑按钮」，
  其余字段收进编辑弹窗，触屏设备不使用悬停提示。
- 「模型」页签由「任务模型」表 + 「模型库」表组成（去掉原「模型管理」表）。

---

## 9. 运行时解析链路

```
通道 → channelSlotPlan(ch)
     → 引用流的 sources[].features
     → 每个 feature 经 tasks[task].model 展开
     → 同模型去重、报警类别取并集
     → resolveChannelSlots() 建槽位
     → decoder buildCascadeTasks() 建推理任务
     → AlarmManager 按槽位报警类别 + 看护状态机分派报警
```

唯一解析点：`ConfigManager::channelSlotPlan()` / `ModelRegistry::resolveChannelSlots()`。
界面展示（模型库「使用视频流」、流列表「开启功能」）走 `stream_model_link.h` 同一口径。

---

## 10. 待确认事项

1. 五个任务的 id / 中文名是否与现场口径一致（`ppe/smoking/fire/ladder_guard/fire_guard`）。
2. 三个检测任务的默认报警类别是否符合预期（`ppe→un_helmet`、`smoking→cigarette`、`fire→fire,smoke`）。
3. 「动火看护」默认 `minPersons=2`（作业人 + 监火人）是否保持。
4. 看护任务依赖 `ppe` 提供人员框这一约束是否需要在界面上做强提示（当前仅在本文档说明）。

---

## 11. 弹窗交互确认结论与落地（2026-12-04 已确认，本期实现）

针对「触屏弹窗右上角三钮过小 / 弹窗尺寸偏小且无法拖边缘放大」的方案讨论，
五条取舍已确认，全部落地在 `src/ui/core/qthelper.cpp` 的 `installTouchDialogPolicy()`
与 `src/ui/mainwindow/frmmain.cpp`。进程级事件过滤器作用于**所有 QDialog**，无需逐个改弹窗。

| # | 确认结论 | 落地位置与做法 |
|---|---|---|
| 1 | 弹窗全部位于非监控界面，无需考虑遮挡场景 | `applyTouchDialogSize()` 按触发屏 `availableGeometry()` 的 88% 预设尺寸并居中；`QMessageBox` 与 `askConfirm` 保持紧凑；解开 `initDialog()` 的 `setFixedSize` |
| 2 | 第 2 项需求需要实现：有未保存修改时关闭一律二次确认 | `wireDirtySignals()` Show 后接用户改动信号打脏标记；`allowDialogExit()` 让所有退出类按钮先过 `askConfirm()` 大按钮确认框，默认落「取消」。异步投递，避免事件过滤器里开嵌套模态循环 |
| 3 | 仅允许退出登录操作 | `frmMain::initForm()` 隐藏整个 `widgetMenu`；登录页删除「退出程序」按钮与 `exitProgramRequested` 信号；`systemExit()` 只记日志，`on_btnMenu_Close_clicked()` 不再退出。程序退出只由 `main.cpp` 的 SIGTERM/SIGINT 触发 |
| 4 | 只能通过确认键退出 | 吞掉 `Key_Escape`；`spontaneous` 的 `QEvent::Close` 一律 `ignore()`（程序内部 `close()` 放行以保留各 Dialog 的收尾）；不实现点击遮罩关闭。全局 QSS 把弹窗按钮抬到 220×106，无按钮的弹窗由 `ensureTouchExitKey()` 补一颗大号「关闭」 |
| 5 | 是：系统对话框纳入本期 | `Qt::AA_DontUseNativeDialogs`（在 `QApplication` 构造前设置）让静态版 `QFileDialog`/`QInputDialog` 成为 Qt QDialog；过滤器覆盖它们与全部静态 `QMessageBox` |

隐藏三钮的做法是 `Qt::CustomizeWindowHint | Qt::WindowTitleHint` 并清掉
Min/Max/Close/SystemMenu/ContextHelp hint —— 标题栏保留（可发现性不丢），三钮消失。
注意：改 `windowFlags` 会连带 hide，Show 事件兜底里必须补一次 `show()`。
新弹窗的「确定/保存」类按钮不要取「取消/关闭/退出/返回/放弃」等名字，
否则会被二次确认逻辑当成退出键接管。
