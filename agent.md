# agent.md — 项目协作与代码结构速查

> 本文件原先不存在，本次梳理后新建。用于给后续开发/审查提供项目脉络、关键约束和本次结构优化结论。

## 1. 项目定位与分层

- 项目是 RK3588 边缘视频分析盒：多路视频解码 → YOLO 推理 → 业务报警 → 本机 UI/SQLite → Pad（HTTP/WS）上行。
- 代码分层：
  - `src/base/`：配置、运行时路径等基础设施。
  - `src/ai/`：模型仓库、检测、任务定义。
  - `src/media/reader/`：解码、推理节拍、抓拍/片段、各业务报警的触发源。
  - `src/biz/alarm/`：报警判定、限流/去重、记录组装、通知编排。
  - `src/biz/db/`、`src/biz/pad/`、`src/biz/ws/`：持久化、Pad 接口、报警上行。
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
| `src/biz/alarm/alarm_track_gate.h/.cpp` | `alarmtrack::Gate`：跨推理批 IoU 关联、`hits` + 存活时长双条件、`recorded` 抑制、过期淘汰。 |
| `src/biz/alarm/alarm_manager.h/.cpp` | 四条 `ingest*()` 入口、限流键、报警记录组装、存储通知编排、`resetThrottles()`。 |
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

- `src/biz/alarm/README.md` 的键描述同步为 `TrackKey` 三元组。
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
