# agent.md — 项目协作与代码结构速查

> 本文件原先不存在，本次梳理后新建。用于给后续开发/审查提供项目脉络、关键约束和本次结构优化结论。

## 1. 项目定位与分层

- 项目是 RK3588 边缘视频分析盒：多路视频解码 → YOLO 推理 → 业务报警 → 本机 UI/SQLite → Pad（HTTP/WS）上行。
- 代码分层：
  - `src/base/`：配置、运行时路径等基础设施。
  - `src/ai/`：模型仓库、检测、任务定义。
  - `src/media/reader/`：解码、推理节拍、抓拍/片段、各业务报警的触发源。
  - `src/business/alarm/`：报警判定、限流/去重、记录组装、通知编排。
  - `src/business/database/`、`src/business/pad/`、`src/business/websocket/`：持久化、Pad 接口、报警上行。
  - `src/ui/`：Qt 界面；`tests/`：离线自检。

## 2. 报警链路主线

```
解码线程（每 3 个上屏帧推理一次）
  ├─ ingest()                    普通检测：alarmtrack::Gate 事件判定 + 2 秒兜底窗口
  ├─ ingestFenceAlarm()          围栏：上游进入沿 + geofence.throttleSeconds
  ├─ ingestLadderAlarm()         登高：状态机进入 ALARM 沿 + 2 秒窗口
  └─ ingestFireAlarm()           动火：状态机进入 ALARM 沿 + 2 秒窗口
        ↓
storeAndNotify() → 内存窗口(≤1000) → AlarmDAO → SQLite
        ↓
alarmGenerated / statsUpdated → UI + AlarmUplink → Pad
```

关键约束：去重判定必须留在 `ingest*()` 入口/解码线程，不能下沉到 `storeAndNotify()` 或上行层，否则逐批框、命中批次数和轨迹身份都已丢失，且会造成“本机有、Pad 无”的不一致。

## 3. 报警去重模块现状

### 3.1 目标

把普通检测报警从“持续违规每 2 秒重报”的电平语义，改为“每个目标事件一条”的事件语义；围栏/登高/动火不受影响。

### 3.2 核心文件

| 文件 | 职责 |
| --- | --- |
| `src/business/alarm/alarm_track_gate.h/.cpp` | `alarmtrack::Gate`：跨推理批 IoU 关联、`hits` + 存活时长双条件、`recorded` 抑制、过期淘汰。 |
| `src/business/alarm/alarm_manager.h/.cpp` | 四条 `ingest*()` 入口、限流键、报警记录组装、存储通知编排、`resetThrottles()`。 |
| `config_example.json`、`ConfigManager` | `alarm.track.minSeconds/minHits/keepSeconds` 默认值与非法值回退。 |
| `tests/test_alarm_track.cpp` | Gate 纯逻辑 C1~C12 + `ingest()` 接线 I1~I3。 |

### 3.3 判定口径

- 判定周期：每个推理批次（每 3 个上屏帧）；`hits` 是批次数，不是视频帧数。
- 时间源：`steady_clock` 单调纳秒；展示时间仍用帧时间，二者分离，避免 NTP 回拨影响判定。
- 分区键：`TrackKey{channel, slot, clsId}` 三元组，与 2 秒窗口键 `"通道:槽位:cls_id"` 一一对应。
- 关联：每分区内 IoU 一对一贪心，`iouThr=0.3`；同批已命中的轨迹跳过，避免重复框灌 `hits`。
- 确认：未 `recorded` 且 `hits>=3` 且存活 `>=1s` 且 2 秒窗口放行，四者缺一不可。
- 抑制：确认后 `recorded=true`，轨迹存续期内不再报；连续消失 `>3s` 后淘汰，再出现算新事件。
- 恢复：2 秒窗口未开时不烧确认沿，下批补记；退出登录 `resetThrottles()` 同步清窗口和轨迹。

## 4. 本次结构优化

### 4.1 消除键编码冗余与碰撞风险

- 原实现用 `channel*1e6 + slot*1e3 + cls_id` 作为 Gate 键，隐含 `slot<1000 && cls_id<1000`，越界会撞键。
- 新增 `alarmtrack::TrackKey` 三元组及哈希，`observe()` / `trackCount()` / `tracks_` 全部改用结构化键；`ingest()` 调用点同步更新。
- 新增 C12 回归用例：旧编码下 `(slot=1,cls=0)` 与 `(slot=0,cls=1000)` 会撞成 1000，新实现必须互不影响。

### 4.2 抽取重复报警的公共模板

- 围栏、登高、动火三条路径原先各自重复：取单调时间 → 加锁 → 拼键 → 窗口判定 → 写时间戳 → `makeAlarmRecord()` → 写 `modelVersion` → 存检测明细 → 日志。
- 新增 `AlarmManager::makeWindowedAlarm()`：在 `mutex_` 内统一完成“窗口判定 → 建记录 → 存明细”，返回 `std::optional<AlarmRecord>`；空值表示被窗口抑制。
- 三个 `ingest*()` 只保留各自的键格式、窗口长度、`alarmType` 和特有溯源字段，代码职责更单一。
- 普通检测 `ingest()` 因需先做 Gate 判定，仍保留自己的锁内流程，不与公共模板强行合并。

### 4.3 参数收口

- Gate 可脱离 `ConfigManager` 单测，因此在 `observe()` 内对 `iouThr` / `minAliveNs` / `keepNs` / `minHits` 做本地夹取，防止 standalone 调用传入负数或越界值导致“全匹配/永不过期”。
- 保留“脏配置 `minHits<=0` 时新候选不首帧即报”的既有契约。

### 4.4 文档与测试同步

- `src/business/alarm/README.md` 的键描述同步为 `TrackKey` 三元组。
- `CMakeLists.txt` 中 `test_alarm_track` 目标无需改动；交叉构建目录下 `test_alarm_track` 与 `idge` 均已增量编译通过。

## 5. 维护约定

1. 涉及报警去重键时，优先检查 `TrackKey` 与 `lastAlarmTime_` 字符串键是否仍一一对应。
2. 新增报警路径时，若上游已有进入沿判定，复用 `makeWindowedAlarm()`；若是逐批检测流，先判断是否应接 `alarmtrack::Gate`。
3. 不要在 DB/上行层做内容去重；ID 幂等只用于重放兜底，不替代源头判定。
4. 修改 Gate 判定语义时，`tests/test_alarm_track.cpp` 的 C1~C12 与 I1~I3 必须同步更新。
5. `resetThrottles()` 必须同时清 `lastAlarmTime_` 和 `alarmTrackGate_`；只清一个会让老状态吞掉新会话第一条报警。
6. 多实例/分布式去重目前仍是方案层面：需要共享状态、统一业务键、原子状态迁移、`event_id` 幂等与 `epoch` 重置广播；不要误认为现有内存态天然支持。

## 6. 验证记录

- `cmake --build build/build_rk3588_linux --target test_alarm_track -j4`：通过。
- `cmake --build build/build_rk3588_linux --target idge -j4`：通过。
- `./build-linux.sh -t rk3588 -b Release`：全量构建 + 安装通过（修复 `test_fence_canvas` 链接 `qthelper.cpp` 后复验）。
- 运行态测试产物为 aarch64，当前容器无法直接执行（qemu 不可用），运行验证需在板端执行 `./build/build_rk3588_linux/test_alarm_track`。

## 7. 后续关注

- 多实例共享去重状态尚未落地；如部署形态变化，应优先实现 `event_key + epoch + event_id + version` 的共享状态表/服务。
- `iouThr`、`kRecordedKeepIou`、2 秒窗口、推理抽帧节拍仍是编译期常量；现场若要求可调，应作为新增配置项完整走配置校验、示例、文档和测试，而不是散落改常量。

## 8. 10 寸工地屏 UI 优化（P0-P3 已落地）

- 已确认决策：登录后仍进视频页；顶部导航/调试设置入口不移动；报警页卡片优先、表格为二级紧凑模式；仅处置报警保留备注输入；危险操作统一二次确认；无触摸灵敏度硬件调节。
- P0：`theme.h` 抬大图标钮（48→64）、表格行（60→72），新增 T0 一级动作令牌；标题栏按钮 44→64、视频放大钮随令牌放大、报警侧栏卡片 80→110；`QtHelper::askConfirm()` 全站替换为手搭大按钮确认框，原有调用点自动生效；照片删除二次确认。
- P1：报警页默认卡片视图，表格降为切换项；顶部导航未改。后续按现场反馈删除视频页底部快捷条，卡片只保留“详情”。
- P2：处置备注加 6 个常用模板 chip + 大输入框，提交处置前二次确认；围栏增加“完成绘制”按钮，取消双击依赖；点名任务创建改为班前/班后/临时模板点选，去掉 `QInputDialog`。
- P3：`idge`、`test_alarm_track`、`test_pad_ws_server` 交叉编译通过；运行态验收需在板端用 `IDGE_TOUCHDUMP=1` 复测命中区，并做戴手套/强光实测。

## 9. 2026-11-26 界面微调

- 视频监控页：删除页面下方全部按钮，移除 `frmVideoWindow` 的快捷条信号/事件重写与 `frmMain` 页面联动代码。
- 报警数据页：移除“查看现场”“标记已读”，仅保留“详情”；默认卡片整卡可点进详情，尺寸 110px，样式参照视频右栏 `alarmItem`；紧凑表格里的“详情”也改为同款卡片按钮。
- 全局字体：`QtHelper::setFont(20→24)`、`blacksoft.css` 全局控件 `20→24`、`theme.h` 字阶整体上调；标题栏主标题 `24→30`，标题栏 QSS `30px`，导航/角标 `FS_NAV_TOUCH=26`，导航最小宽度 132→160，标题栏窗口按钮区 160→220。
- 全量 `./build-linux.sh -t rk3588 -b Release` 构建 + 安装通过。

## 10. 2026-11-27 强光/手套适配批次

- 高对比：主题色板与 `blacksoft.css` 同步改为深海军蓝底 + 纯白文字 + 亮边框/亮选中行（`theme.h` 与 css 是同一份事实源，改一处必须改另一处；`theme::miniButton()/mainButton()` 里原写死的边框/强调色也改成取常量）。
- 手套命中区：T1 58→64（总高 82px）、T2 46→50（64px）、T3 34→40（58px）、表格行 72→80、指示器 40→52；`roll_call_widget`/`equipment_inventory_widget` 的行高与 cell 容器高度改吃 `theme::TOUCH_TABLE_ROW`，扫码/识别对话框按钮改吃 `theme::TOUCH_MAIN_H`。
- 误操作收敛：`systemExit()`、`onLogoutRequested()`、`AlarmDetailDialog::onMarkFalsePositive()` 三处系统 `QMessageBox` 换成 `QtHelper::askConfirm()`（220×104 大按钮、默认取消、按触发窗口所在屏居中）。
- 现场反馈：智能识别页/README 同步为当前的两张卡片。（登录页状态行方案 2026-11-27 已回退，见 §13。）
- 手势：`QScroller::DragStartDistance` 0.005→0.007（19→26px），避免戴手套落点抖动被判成滑动。

## 11. 2026-11-27 截字 / 分组框标题重叠修复

- 根因：`getStyle()` 逐 token 读取 CSS，`.QGroupBox` 里 `border:1px solid …;` 后面的
  `margin-top` 被 `skipTo('}')` 吃掉；`QGroupBox::title` 的 `subcontrol-position:left top`
  与 `padding:0 4px` 同样被拆行。标题因此没有上边距、压在边框上。
- 修复：CSS 里 border 拆成 `border-width/style/color` 单 token，margin-top 56px（覆盖 52px 勾选指示器）；
  title 去掉多 token 的 subcontrol-position（默认 top left），padding 拆四个单 token；
  `theme::panel()` 同步显式写 margin-top，常量 `GROUPBOX_TITLE_MARGIN=56`。
- 截字：`.ui` 里四颗「浏览...」80px 硬上限、`labWsUrl`/`labThrottle`/`labGrace`/
  `labClear` 等最小宽度按旧字号给小了，全部在 `initDebugPage()` 代码里抬下限（不改 `.ui`）；
  看板类别名改 `minimumWidth(160)`。
- 审计：新增 `IDGE_TEXTDUMP=1` 探针（`QtHelper::dumpTextTruncation()`），按控件自身字体算
  `need/avail` 打 `[TEXT]` 日志；与 `IDGE_TOUCHDUMP` 同在 `frmMain` 构造末尾挂 2s 定时器。
- 口径：以后新增中文标签别再照 13/20px 时代给 120px 下限；QSS 里任何多 token 声明
  后面都不能跟需要生效的声明，除非确认走的是内联样式（不经 `getStyle()`）。

## 12. 2026-11-27 亮色默认 + 运行期主题切换

- 默认亮色：`theme::Mode::Light` 为缺省，偏好落 `data/ui_theme.ini`（`mode=light|dark`）。
- 色表：`theme.h` 常量仍是 dark 令牌；`theme.cpp::kColors[]` 同时登记 dark/light 值，
  `theme::color()` 给 helper 用，`theme::normalizeStyleSheet()` 做「色值→token→当前主题色」的幂等归一化。
  两套主题不得出现跨主题同色不同义，否则 token 化会歧义。
- 生效链路：设置页切钮 → `setMode()` 持久化 → `frmMain::initStyle()` 重生成全局 QSS
  （在取 `qss.mid(20,7)`/`getQssColor()` 之前归一化）→ `QtHelper::rethemeWidgets(nullptr)` 扫全部内联样式；
  按需 new 的对话框由 `QtHelper::installThemeFilter()` 在首次 Show 时补扫。
- 构建：`test_fence_canvas` 单独编 `qthelper.cpp`，CMake 里已补 `src/ui/core/theme.cpp`，
  否则 `theme::color/mode/normalizeStyleSheet` 链接失败。
- 验证：`idge` 与 `test_fence_canvas` 增量构建通过；切主题后需重点看导航选中态、表格选中行、
  禁用态、确认框按钮与可勾选分组框标题的对比度。

## 13. 2026-11-27 登录页口径回调

- 口径（本轮定案）：登录页**保留现有结构与样式**，只做配色随主题（全色值过 `theme::color()`），
  页面上不放任何提示性文案；失败原因只经 `loginFailed` 进 `frmMain` 日志，不落在页面上。
- 此前"左品牌卡 + 右操作卡 + 渐变背景 + 状态行"的重做已整体回退；
  `frmMain::initNewPages()` 恢复 `LoginWidget{background: theme::color(BG)}` 覆盖（无类型选择器会漏色给子件）。

## 14. 2026-11-27 亮色主题收敛批次

- 内联 QSS 令牌收敛：全仓 180 处 `.arg(theme::X)` / `QString::fromLatin1(theme::X)` 直接拼
  dark 令牌值的写法统一包 `theme::color()`（含带三元/变量混合的 `.arg`），共 18 个文件；
  漏包装会让控件在默认亮色下渲染深色值，直到下一次手动切主题才被 `rethemeWidgets()` 的
  归一化"顺带"纠正——那是巧合不是机制。
- `alarm_list_widget` 的 `statusColor()/levelColor()` 从写死 Material RGB 改为
  `QColor(theme::color(语义令牌))`（中性灰保留）；"一般"档文字色从纯白改 `theme::TEXT` 映射，
  亮色下不再不可读。
- `fence_canvas` 空态底色：不再写死 `#10141C`，改取 FIELD 令牌（暗 `#111C2E` / 亮 `#E8EFF6`），
  "等待视频画面…"文字色随主题（TEXT_MUTED）；有视频帧时这条底色只是被画面压住的边带，不动。
  ⚠ 连带：`test_fence_canvas` 的 I9 断言原本钉死 `QColor(16,20,28)`，已改成期望
  `QColor(theme::color(theme::FIELD))` 并加一条"切 Dark 后底色确实跟着变"的断言。
- 构建：`idge` 与 `test_fence_canvas` 增量构建通过；`./build-linux.sh -t rk3588 -b Release` 全量通过。
  ⚠ 第二个坑：`geofence_shots`（tools/geofence_shots）也单独编 `fence_canvas.cpp`，同样必须链
  `src/ui/core/theme.cpp`，否则 `theme::color` undefined reference——CMake 里已补。
  以后凡是单独编 UI 控件的离线目标，都要照着带上 theme.cpp。
- 彩底前景：新增 `theme::onColor(darkColor)` + 新令牌 `ONSOLID`（dark `#0D1B2A` / light `#FBFDFF`），
  按 **dark 档底色亮度**（阈值 0.18）决定实心色块上的前景令牌：彩底→ONSOLID、中性面→TEXT。
  判据只看 dark 值是为了让这个决定与主题无关（返回令牌而非实色，切主题时才会被重渲染成正确前景）。
  `miniButton()/mainButton()` 的前景已改走它；`roll_call_widget`/`equipment_inventory_widget`
  行内钮原先 hover/pressed 写死 `color: white`，亮色主题下是白压白（对比 1.05），一并改掉。
- light `SUCCESS` 从 `#1B7F4B`（压在浅底上 4.50，踩线）深一档到 `#166B40`（5.86）。
- 对比度实测（探针跑 `theme::color`/`onColor` 全组合）：两套主题下文字/底、彩底按钮前景
  全部 ≥4.5；`normalizeStyleSheet()` 对同一串二次归一化结果不变（幂等）。
