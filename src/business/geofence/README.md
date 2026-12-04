# src/business/geofence

> 所属域：**biz 业务域**（目录重组 S4d 迁入）

## 功能概述
电子围栏模块。支持在视频 overlay 上绘制矩形/多边形围栏，**每个形状自带角色**
（`forbidden` 禁区 / `workzone` 岗区域），并判断目标是"闯入了禁区"还是"离开了岗区域"。

**围栏不属于级联**：它不自带模型、不占推理任务，而是复用该通道已有模型产出的检测结果，
只做几何判定。触发类别是**单值** `geofence.alarmClass`（默认 `person`），
不是模型参数、也不是列表——围栏问的是"这一路里是不是人"。

**禁区与岗区域可以在同一通道混用**，各自的归约方式不同（这不是一个开关的两种取值）：
- 禁区 = **命中任意一个**就报（OR，逐形状判定，返回命中的 `shapeIndex`）；
- 岗区域 = **在所有岗区域之外**才报（AND，`shapeIndex` 恒为 -1，没有单一责任形状）。
  推论：人在**任一**岗区域内即不算离岗，即使他同时站在第二个岗区域之外。

## 文件清单

| 文件 | 说明 |
| --- | --- |
| `fence_shape.h` | 几何数据结构：`Point`/`Rectangle`/`ShapeType`/`FenceRole`/`FenceShape`/`ChannelFence`；归一化基准 `kFenceNormBase` 与 `normFromPixel`/`pixelFromNorm` 互转；`roleFromString`/`roleToString` 是无 Qt 依赖的小 helper（迁移与离线自测共用） |
| `fence_checker.h/.cpp` | 无状态算法：射线法命中、脚点归一化、`checkDetection` 返回 `FenceViolation`（`None`/`Intrusion`/`Absence`） |
| `fence_manager.h/.cpp` | 单例数据管理：config.json 读写、per-channel 围栏；**老配置的像素坐标在 `loadFromConfig` 里一次性换算成归一化** |
| `fence_overlay.h/.cpp` | 透明覆盖层 QWidget：绘制与鼠标交互（矩形/多边形/删除），按角色配色与 `setRole`；归一化↔像素的换算基准由 `setContentRect` 提供 |
| `pad_fence_store.h/.cpp` | **Pad 接口 v1 §5 那套围栏**的存储与版本状态机：`pad_fences`/`pad_fence_versions` 两张表、`regions` 的 8 条校验、草稿/生效/停用三态流转。与上面 `FenceManager` **没有任何共享**（见下节） |
| `fence_frame_renderer.h/.cpp` | §5.3 要的"合成生效画面"PNG：1280×720，apply 时刻的真实帧等比铺底（取不到帧退深色底 + 网格）+ 按 `ruleType` 填色的区域 + 编号圆盘，写到 `<媒体根>/fence-frames/<fenceId>/v<n>.png`；`renderFenceImage` 另供管理页草稿黑底预览（不落盘）；RECT 一律按外接矩形画，点序出口归一为 左上→右上→右下→左下。**归一化→像素按底图 letterbox 后的内容矩形换算**（无底图=满幅），与 overlay/编辑画布同口径——乘整幅画布会让非 16:9 帧上的示意图围栏拉宽偏移（2026-11-17 修，判据见 test_fence_canvas G 组） |

## 核心类与数据流
- **FenceChecker**（全静态方法）：
  - `pointInPolygon`：射线法（crossing number），O(n)，支持凹多边形。
  - `isInsideFence`：取检测框**底边中点**（脚点，帧坐标）→ `norm = 脚点 * 10000 / 帧尺寸`
    → 与同样是归一化坐标的围栏比。**不收 overlay/widget 尺寸**（旧实现收，并据此反算
    letterbox，换视图即失配）。
  - `checkDetection`：单遍扫描该通道所有形状，裁决顺序是**禁区优先**：
    1. 命中任一禁区 → `{Intrusion, Forbidden, 该形状下标}` 并立即返回；
    2. 否则该通道有岗区域且一个人都不在 → `{Absence, Workzone, -1}`；
    3. 否则 `None`。
    禁区优先的理由：禁区命中是正向几何事实，离岗是对整张形状表的负向推断；
    同一具身体同时满足两个条件时发两条，会把一次事件拆成两次处置。
    第 2 步的"该通道有岗区域"是**必需的守卫**——少了它，纯禁区通道会把每个人每帧都判离岗。
- **FenceManager**（单例）：`loadFromConfig`/`saveToConfig` 与 config.json `geofence` 段互转；
  `channelFence(ch)` 按值返回快照供解码线程只读使用；`alarmClass()` 是单值（旧 `alarmClasses()`
  列表与忽略入参、硬编码 `{"person"}` 的假 `setAlarmClasses()` 已删除）。
  **老配置迁移在 `loadFromConfig` 里做**，不在 `ConfigManager::migrateSchemaV2()`：后者是一次性闸门、
  板端已跑过、且不触碰 `channels/*/shapes`，重新武装它会误伤现场围栏。规则：形状有 `role` 键就以它为准，
  没有就按当时的 `geofence.mode` 推断（`outside_alarm`→岗区域，其余→禁区）并置脏标记，
  加载末尾落盘一次 → 幂等，第二次加载走显式分支，此后 `mode` 再也影响不到角色。
  **坐标迁移同一条路径**：通道对象没有 `coord:"norm"` 且有形状时，按"旧画布 = 内容区"近似换算
  （见下方注意事项），换算完置脏标记落盘并打一条中文告警；`overlay_w/overlay_h` 就此退役不再写回。
  连画布尺寸都没记录、无法换算的通道，`saveToConfig` 如实写 `coord:"pixel"` 而不是谎报 `norm`，
  告警每次启动都重复，直到用户删了重画（`setChannelFence` 会清掉该通道的 pixel 标记）。
- **FenceOverlay（只读）**：只负责把 `FenceManager` 的围栏画到视频上，不再接收鼠标、
  不提供绘制/删除入口；围栏的新增、改角色、停用都在标题栏「电子围栏」页完成。
  画与存的换算基准来自 `setContentRect()`（GLVideoWidget 的内容矩形），所以换视图/换窗口尺寸都不动围栏语义。
  配色唯一出处是 `fence_palette.h`：禁区 `#E53935`、岗区域 `#FB8C00`，与管理页一致。
  `reloadForTask("")` 登出时会对每一路补发 `fenceChanged`，确保旧线框被擦掉。

数据流：
```
管理：标题栏「电子围栏」页（Pad 围栏库）→ 应用/停用 → FenceManager 合并 → fenceChanged
判定：解码线程（每帧，槽循环结束后一次，通道级而非槽位级）
      → 收集类别 == alarmClass 的检测候选
      → FenceManager::channelFence(ch)(快照) → FenceChecker::checkDetection → FenceViolation
      → 进入沿判定（IoU 事件表按角色分池，在解码器里，不在本模块）
      → AlarmManager::ingestFenceAlarm(..., role)（节流键含角色，下限 geofence.throttleSeconds）
```

## 报警语义：按角色判定 + 进入沿，不是电平

**两种角色各自的"报一次"含义：**
- 禁区：**一个人走进禁区 → 报 1 条「闯入禁区」；站在里面不动 → 不再报；离开 1.5 秒后再进 → 再报 1 条。**
- 岗区域：**检到一个人、而他在所有岗区域之外 → 报 1 条「离岗」；一直在外面站着 → 静默；
  回到岗区域内待 >1.5 秒再出来 → 再报 1 条。**
  注意离岗**仍以"检到一个人"为前提**——没人 = 岗位无人，本轮明确不做，别把它读成空岗告警。

事件状态由 `FFmpegVideoDecoder::fenceTracks_` 维护（每通道一份、只被该通道解码线程访问）：
违规目标与进行中的事件做 IoU 匹配（阈值 0.3，比绘图平滑的 0.2 严——这里误匹配会把
两次独立入侵并成一条报警），匹配上只续期不报警；匹配不上即"新事件"，报警并建事件；
连续 1.5 秒没被命中就认为事件结束。**匹配前先比角色、不同角色直接跳过**：
漏掉这一步，同一个人的闯入 track 会把他随后的离岗命中"续期"掉，离岗永久静默——
这是最难查的失效方向，而且 track 数量按角色翻倍是预期的。

`geofence.throttleSeconds`（默认 10 秒）退到事件之下做**兜底下限**，节流键是
`通道:角色:类别`（`alarmType` 的 `fence_in`/`fence_out` 同源），所以**闯入后 10 秒内的离岗不会被吞**——
键里少了角色段就会互相吞。想"每次进入都单独留档"把窗口调小。
调试页那行围栏日志会把"候选/违规(侵入x/离岗y)/新事件/报警条数"并排打出来，
报警数 < 违规数就说明被下限兜住了。

本模块只提供几何判定与形状/角色/开关/类别，**不参与事件跟踪**。
`geofence.mode` 已退役（唯一读者是 `loadFromConfig` 的迁移分支），运行期判断一律看形状角色。

## 使用方法
```cpp
FenceManager::instance().loadFromConfig();
FenceShape s; s.type = ShapeType::Polygon;
s.role   = geofence::FenceRole::Workzone;        // 不给就是禁区（安全的失效方向）
s.points = {{1000,1000},{5000,500},{2500,4000}};  // 归一化：0..10000 = 0.01%
FenceManager::instance().addShape(ch, s);
FenceManager::instance().saveToConfig();

auto v = FenceChecker::checkDetection(det, srcW, srcH, modelW, modelH, cf);
if (v.verdict != geofence::FenceVerdict::None) { /* v.role / v.shapeIndex 决定报什么、报哪个 */ }
```
`tests/test_geofence_role.cpp` 是这套裁决的离线契约自检（9 组断言，无 GUI 依赖）。
第 9 组是本轮唯一能**离线**证明"换视图尺寸不漂"的东西：它逐像素扫三种画布，
锁 `pixelFromNorm(normFromPixel(px))==px` 与往返误差上限，配一个跨帧尺寸的判定用例。

## 本目录里有**两套**围栏，别混

| | 本机围栏（上面整篇） | Pad v1 围栏（`pad_fence_store`） |
| --- | --- | --- |
| 存哪 | `config.json` 的 `geofence.channels[].shapes` | `idge.db` 的 `pad_fences` + `pad_fence_versions` |
| 谁画 | 界面上的 `FenceOverlay` | Pad 通过 `POST /api/fences/save-draft` 传 `regions`；管理页 `FenceCanvas` 也可画/改（2026-11-17 起新画多边形**第 3 点落地自动闭合**，绘制中与 Edit 锚点均带顶点序号；Edit 态**空白处单击追加顶点**，按 1-2-…-n-1 点序闭合，三角形可长成任意 n 边形；拖锚点改形状、拖内部整体平移；删除走「删除」工具、取消/撤点走工具栏按钮——全触屏口径不收右键、不叠操作提示） |
| 坐标 | 归一化 `0..10000`（`kFenceNormBase`），两轴各除各的 | 归一化 `0..1`（v1 §13.4.3），越界**判 422/4001 而不是 clamp** |
| 形状 | 矩形 2 对角点 / 多边形 ≥3 | `RECT` 恰好 4 点 / `POLYGON` 3–20 点，每版本 ≤8 区域 |
| 角色 | `forbidden` / `workzone`（决定闯入还是离岗） | `INTRUSION` / `CROSS`（v1 的两个词，出站原样回显） |
| 版本 | 无版本概念，存即生效 | DRAFT → apply → ACTIVE，旧 ACTIVE 转 DISABLED（终态） |
| **驱动检测？** | **是**，解码线程逐帧判定 | **否**——存下来、按 v1 读回来，仅此而已 |

**两套没有打通，这是本轮的定案而不是待办**：让 Pad 画的区域直接驱动本机判定，要先把
`ruleType`→`FenceRole`、`0..1`→`0..10000`、"每版本一套形状"→"每通道一份当前形状表"三层映射定下来，
而规约没写 `CROSS` 对应本机哪个角色（`CROSS` 字面是"越界"，本机的岗区域离岗是"在所有岗区域之外"，
两者不等价）。猜测的代价是现场按 Pad 下发围栏后检测行为变了却没人能解释，所以宁可两套并存。
`src/business/pad/README.md` 的「HTTP 面还没定…第 1 条」记的就是这件事。

`PadFenceStore` 全部方法都是 `const`：它不持有连接也不持有状态（每次都从
`DatabaseManager::instance().database()` 拿本线程那个连接），所以能被路由 lambda 按值捕获。
`activeVersion`/`draftVersion` 是**查出来的、不是存的**——存成列就有和 `status` 分叉的可能。

`renderFenceFrame()` 渲的是**合成底图，不含任何实时帧**：叠一帧真实视频要 `biz → ui`
反向拿最新帧（分层禁止），本轮没做。规约 §5.3 那句"合成生效画面"到底要不要有画面内容，
属于待对方确认的一项，已写在 pad 的 README 里。

## 依赖关系
- `src/ai/yolo11/common.hpp`：`object_detect_result`/`image_rect_t`。
- `src/base/config/ConfigManager.h`：`geofence` 配置段读写。
- `src/business/database/database_manager.h`：`PadFenceStore` 取本线程那条 SQL 连接（同层向下，合法边）。
- Qt Widgets：`QWidget`/`QPainter`/`QPainterPath`（overlay 绘制）。
- Qt Gui only：`fence_frame_renderer` 用 `QImage`+`QPainter`，**不含 widget**，所以能被
  `biz/pad` 的路由在 GUI 线程上调（也才能被 `tests/test_pad_http_api.cpp` 覆盖到）。
  ⚠ 它要求进程里已有 `QGuiApplication` + 平台插件：`QCoreApplication` 下第一次 `drawText`
  会在字体库里段错误（板端实测 gdb #0 在 libQt5Gui），自测因此显式钉 `QT_QPA_PLATFORM=offscreen`。

## 注意事项
- **坐标系约定（易错点，2026-10-30 起）**：围栏顶点存的是**视频内容空间的归一化坐标**
  （`kFenceNormBase = 10000`，横轴按帧宽归一、纵轴按帧高归一，两轴各除各的 ⇒ 与宽高比无关）。
  判定端只做"脚点帧坐标 → 归一化"，**不需要任何 widget 几何**；绘制端只做"归一化 → 内容矩形内像素"，
  基准来自 `GLVideoWidget::contentRect()`。**两侧不再共享画布尺寸**，所以换 2x2/单路放大、
  换窗口大小、进全屏都不会让围栏漂。`pointInRect`/`pointInPolygon`/`toRect()` 一行没改 ——
  内外判定在仿射变换下不变，改的只是输入点所在的空间。
  允许出现 0..10000 之外的值（用户把围栏画进黑边）：刻意不 clamp，画出来什么样，判的就是什么样。
- **老数据换算是一次近似，不是无损**：旧的 `config.json` 只记了 `overlay_w/h`（widget 尺寸），
  **没记当时的视频宽高比**，所以"widget 像素 → 内容空间归一化"天生缺一个条件。
  本轮取可解释的近似：**把老画布整体当成视频内容区**（`norm = px * 10000 / overlay_w` 或 `/ overlay_h`）。
  误差来源是黑边——例如 786x521 的画布装 16:9 内容，上下黑边约 79px，y 方向最多偏 ~7.6%。
  换算后**显示与判定仍自洽**（画出来看到的，就是报警判的），所以用户在页面上看得见偏移、
  重画一次即彻底干净；`loadFromConfig` 会打一条中文告警提示复核。
- **偏移的代价按角色不对称**：同一处几何偏差，在禁区一侧是**漏报闯入**，在岗区域一侧还多会
  **误报离岗**（人实际在岗区域内，换算后落到外面）。所以迁移告警不能只写日志不提示用户。
- 顶点数下限：矩形 2 个对角点（顺序不定，判定前 `toRect` 归一化）；多边形 ≥3，否则判为不在内部。
- **角色创建后不可改**：形状没有稳定 id，删除模式按下标命中，所以 UI 上只能在画之前选角色，
  **改角色 = 删了重画**。默认 `forbidden`（禁区）——解析不出角色键时按"要报警"处理是更安全的失效方向。
- 有围栏数据时 `loadFromConfig` 会自动把总开关置 true。`ChannelFence.enabled` 仍是**通道级**：
  混用两种角色的通道无法只关其中一种。
- FenceManager 无锁，约定"主线程写、解码线程读快照"，跨线程只可经 `channelFence()` 取副本。
- **围栏静默不触发的最常见原因**：该通道挂的模型产不出 `alarmClass`（例如只挂了 PPE 模型，
  标签里没有 `person`）。`FFmpegVideoDecoder::buildCascadeTasks()` 在启动时会打一条
  `[geofence] 通道N 无模型产出类别 person，围栏不会触发`，先看日志别改几何。
  对岗区域这条尤其致命：候选为空时连"人在岗区域外"都无从判定，**整条离岗规则静默失效**。
- **围栏报警的限流与事件跟踪都不在本模块**：`geofence.throttleSeconds`（默认 10 秒）由
  `AlarmManager::ingestFenceAlarm()` 读取执行，"同一个人同一角色只报一次"由解码器的进入沿事件表决定；
  FenceManager 只管形状、角色、开关与类别。
  旧实现借用级联报警路径且无限流（每帧一条），后来加了节流但仍是电平语义（人不动就一直报），现已改为进入沿。
- **`isFenceAlarm` 靠 `alarmType` 前缀恢复**（`alarm_dao.cpp` 读回时判 `startsWith("fence")`）：
  老数据存的是裸 `"fence"`，新数据是 `fence_in`/`fence_out`。改成精确相等会让历史围栏报警
  在重启后掉进「类别」Tab 显示成"person 检测到报警"。
