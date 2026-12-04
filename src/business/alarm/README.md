# src/business/alarm

> 所属域：**biz 业务域**（目录重组 S4d 迁入）

## 功能概述
报警管理模块。负责把检测流水线的原始结果转成"报警"，完成去重限流判定、类别统计、
内存报警列表维护、通道在线状态跟踪，并通过 Qt 信号驱动界面刷新。

注意：本模块负责**判定、内存态报警列表与持久化编排**。它不自己拼 SQL，也不直接落盘
媒体文件——写库统一走 `AlarmDAO`（`src/business/database`），抓拍图由解码侧的 `SnapWriter`、
视频片段由 `ClipWriter`（`src/media/reader`）异步生成后回填路径。

## 文件清单

| 文件 | 说明 |
| --- | --- |
| `alarm_manager.h` | `AlarmRecord` 结构体 + `AlarmManager` 单例声明、限流常量、`SlotContext` |
| `alarm_manager.cpp` | `ingest()`/`ingestFenceAlarm()`/`ingestLadderAlarm()` 判定与限流、`storeAndNotify()` 存储与发信号、`attachVideoClip()` 片段回填、`cleanOldData()` 数据与媒体清理 |
| `alarm_track_gate.h/.cpp` | `alarmtrack::Gate`：普通检测报警的跨批 IoU 轨迹闸门（"每目标事件一条"状态机，纯 STL、可脱离管理器单测，见 `tests/test_alarm_track.cpp`） |

## 核心类与数据流
- **AlarmManager**（`QObject` 单例）：全局唯一。
- **AlarmRecord**：一条报警（时间戳、通道、类别、置信度、确认位、截图路径、视频片段路径、是否围栏报警）。
  围栏报警的 `alarmType` 是 `fence_in`/`fence_out`（闯入禁区/离岗），登高守护是 `ladder_no_spotter`
  （梯上有人、梯下无人看护），动火监护是 `fire_no_watcher`（动火现场不足两人），普通检测报警是 `"detection"`。
  本轮加两个字段承载施工信息：`workerName`（列表那一列直接显示）与 `constructionJson`（整份载荷，
  详情框与上行都从它渲染）。**为什么只有两个**见 `src/business/session/README.md`：字段还没定稿，
  两列的形状让"加字段只动 `ConstructionInfo` 一处"成立。

### 施工信息打戳（`makeAlarmRecord`）与 `resetThrottles`

`makeAlarmRecord()`（静态自由函数，**跑在解码线程上**）里向 `ConstructionSession::snapshot()`
取一次值塞进记录 —— **产生时固化，不在发送/显示时回查会话**。这是两条正确性的前提：
退出登录后重传的那条报警仍带着它产生时的归属；解码线程不持任何跨数据库写的锁。
未登录 ⇒ `snapshot()` 返回空对象 ⇒ 两个字段都空 ⇒ 界面 `—`、上行不带 `construction` 键。

`resetThrottles()` 清两态：`lastAlarmTime_.clear()` + 轨迹闸门 `alarmTrackGate_.reset()`。
**退出登录时必须调**——
限流态是这个内存 map（检测与围栏共用键空间），不清的话重登后 2s（类别）/10s（围栏）窗口内的
第一条报警会被静默吞掉，表现为"换了个人扫码，头一条报警没了"。轨迹闸门必须同清：
只清窗口的话，画面里的老轨迹还是 recorded 态，新目标一 IoU 撞上它报警就被吃掉（围栏踩过同坑）。
实测日志：`AlarmManager: throttle windows cleared ( 7 keys)`。

数据流：
```
解码线程（每帧 × 每个级联槽位）
  → ingest(channel, od, SlotContext{alarmClasses, classNames})   ← 上下文由解码器按通道局部组装，栈上传入
  → 生成 newAlarms(未存/未截图)
  → 收集本帧围栏候选（类别 == geofence.alarmClass 的目标）
  → 槽循环结束后一次通道级合并判定：ingestFenceAlarm(channel, det, ctx, timeNs, role)
  → 同帧梯框+人框对齐后喂登高守护状态机，进入 ALARM 沿才调：ingestLadderAlarm(channel, det, ctx, timeNs, guardId)
  → storeAndNotify(newAlarms) → 存入内存环形列表(≤1000) + AlarmDAO::insertAlarms 落库
  → emit alarmGenerated / statsUpdated → UI 更新
  → (解码侧另投 ClipWriter 任务)

ClipWriter 后台线程(报警 +2s 到点) → dump 裸流/MP4 → attachVideoClip(ids, 裸流路径, mp4 副本路径)
         → 改内存 alarms_ 中同批记录的 videoPath + AlarmDAO::updateVideoPath 落库
         → emit videoClipAttached(ids, 裸流路径, mp4 副本路径)（**当前只有报警上行 url 档是消费者**）
         （UI 不发信号：详情对话框打开时读 alarms() 自然拿到最新路径）

UI/Pad/HTTP 改状态（`acknowledgeAlarmById(id)` / `markAsFalsePositiveById(id)` 成功之后，
UI 两条按钮走这里；v1 §4 的三个 HTTP 入口 `disposeAlarmById` / `markAlarmReadById` /
`markAsFalsePositiveById(id, personId, personName, markedAtInternal)` 也走这里）
         → recordForId(id)：先查内存环形列表，查不到回库 queryById
         → emit alarmStatusChanged(AlarmRecord)（**单条**变更；Pad 靠它立刻下发 alarm_update）
         → ⚠ 三条写路径的顺序都是「**先库 → 再改内存环形列表那份副本 → 最后 emit**」。
           只改库不改副本的写法，会在下次开机 `syncToDatabase()` 整批回写时被打回原状
           （处置在第二天早上神秘复原）。这条有离线契约（`test_pad_http_api` 第 21 组）
         → `markAlarmReadById(id, readAtInternal)` 不改状态：§4.4"读一条报警不算处置"，
           库里已有的 `read_time` 更早时就保留已有的（墙钟回拨也不能把它往后推）
         → `disposeAlarmById` 是唯一能写出 `status='disposed'` 的路径，SQL 里带终态守卫，
           已 `disposed`/`false_alarm` 的行 `numRowsAffected()==0` → 路由回 409/2003
         → acknowledgeAll() **不发这条**：一次可能几千条，逐条广播会把 GUI 线程钉住，
           这批增量交给下一次 sync_request 从库里补漏（口径见 src/business/pad/README.md 第 5 条）
         → 按下标的老接口 acknowledgeAlarm(int) / markAsFalsePositive(int) **也不发**（全工程零调用方）：
           要新增状态入口一律用 ById 版，否则 Pad 那侧永远停在旧状态
```

`isChannelOnline(int)` 是给 HTTP §6/§7.1 用的**唯一**通道在线判据：`/api/streams` 的 `status`
与 `/api/device/status` 的 `cameras[].online` 必须同源，两处各读各的就会出现
"视频页说在线、设备页说离线"（实现是查那张 per-channel 的运行表，不新造状态）。

各判定路径的限流键与窗口**互相独立**：

| 路径 | 键 | 窗口 |
| --- | --- | --- |
| 普通报警 `ingest` | `"通道:槽下标:cls_id"`（如 `"0:1:0"`） | 先过轨迹闸门（`alarm.track.*`，默认存活≥1s 且≥3 个推理批次、每事件一条），`kAlarmThrottleNs` = 2 秒兜底 |
| 围栏报警 `ingestFenceAlarm` | `"通道:fence:角色:类别名"`（如 `"0:fence:in:person"`、`"0:fence:out:person"`） | `geofence.throttleSeconds`，默认 10 秒 |
| 登高守护 `ingestLadderAlarm` | `"通道:ladder:guardId"`（如 `"0:ladder:3"`） | `kAlarmThrottleNs` = 2 秒 |

普通报警键里带槽下标，不同级联槽恰好同类号不再互相压制；围栏键刻意**用类名而不是槽号**，
配置重排槽位顺序后限流窗口依然稳定。
**围栏键里还必须带角色段**：少了它，一个人闯禁区后 10 秒内离开岗区域，那条离岗会被同一个窗口吞掉。
围栏报警的 `alarmType` 按角色分成 `fence_in`（闯入禁区）与 `fence_out`（离岗），
下游（列表 Tab、DB 回读、WS 上行的 `alarm_type`）靠 `startsWith("fence")` **前缀**认围栏——
历史数据存的是裸 `"fence"`，改成精确相等会让老围栏报警重启后掉进「类别」Tab。
**围栏的"只报一次"不是这个窗口给的**：一个人站在围栏里只出一条报警，靠的是解码器里的
进入沿判定（`FFmpegVideoDecoder::fenceTracks_` 用 IoU 把同一目标的连续命中归并成一次事件，
离开 1.5 秒后事件结束、再进来算新事件；**事件表按角色分池，匹配前先比角色**，
否则闯入 track 会把同一个人的离岗命中续期掉、离岗永久静默）。`throttleSeconds` 是它之下的兜底——
进入沿抖动、遮挡后重匹配、或两人几乎同时进入时，每通道每角色每类别窗口内只留第一条。
（历史：早期实现寄生在级联里且无限流，40 秒出 200~340 条；改成节流窗口后仍是"每 10 秒一条"的电平语义，
人不动就一直报。`bypassThrottle` 形参已删除，不存在"豁免限流"的调用路径。）

**普通报警的"每目标只报一条"同样不是 2 秒窗口给的**（2026-11-16 起）：没戴安全帽的人站在镜头前，
过去每 2 秒重报一条，是电平语义。现在报警类别的检出先进 `alarmtrack::Gate`（`ingest` 锁内、
key=`TrackKey{通道, 槽位, cls_id}` 三元组）做跨批 IoU 关联：命中数与存活时长双双达标才确认成"事件"出**一条**，
该轨迹存续期内不再重复；目标消失超过 `keepSeconds` 轨迹销毁，再出现算新事件。
语义移植自 cigarette 跟踪 demo（min_hits / 每 ID 一条 / cooldown 兜底），两处本地化：
关联用轻量 IoU 贪心（与 `fenceTracks_`、`BoxSmoother` 同型），阈值用"批次数 AND 时长"双条件
——推理每 3 帧一次、各源帧率不同，纯帧数口径会随帧率漂。2 秒窗口留在闸门之下防 ID switch 连记；
窗口不开时闸门**不烧掉确认沿**（对齐 demo 的 cooldown 拦截），下一批补记。
围栏/登高各有事件表，不走这个闸门。

## 报警频率的旋钮：哪些可配、哪些是编译期

现场问"报警太频繁，怎么让它多少秒报一次"时，别把话指错层：

1. **置信度**（✅ 可配）：`video.models[<库id>].conf_threshold` → `detect.conf_threshold` → 0.25。
   它决定"有没有这个框"，是**减少误报**的那颗旋钮。每模型一份、改完约 1 秒内生效、不用重开流。
2. **轨迹闸门**（✅ 可配，2026-11-16 起）：`alarm.track.minSeconds`（默认 1.0）/ `minHits`（默认 3）/
   `keepSeconds`（默认 3.0）。它决定"重复的同一目标算几条"，是**减少重报**的那颗旋钮。
   只有 getter、出厂默认会写入，设置页暂无控件（与 `smartRecognition.camera_size` 同口径）。
3. **同签名兜底窗口**（❌ 编译期）：`kAlarmThrottleNs = 2e9`（2 秒），闸门之下防
   ID switch/多人同刻连记；它是 `const`，刻意不再做成可配——重报问题已由第 2 层接走。
4. **抽帧与围栏沿**（❌ 编译期）：`frame_count % 3` 决定推理频率（也就是 `minHits` 的节拍）；
   围栏是**进入沿**事件（人不动不再报）+ 它之下的 `throttleSeconds` 窗口。

⇒ 想"少报误报"拧第 1 层；想"少报重复"拧第 2 层；第 3、4 层要改得动代码。

## 使用方法
```cpp
// 解码线程中：上下文每帧按通道局部组装一次（与阈值共用同一份 slotParams_ 快照），
// 槽循环内逐槽传入
AlarmManager::SlotContext ctx;                 // alarmClasses 空 = 该模型只画框不报警
ctx.alarmClasses = slotParamSnap[k].alarmClasses;
for (const auto &n : slotClassNames_[k]) ctx.classNames << QString::fromStdString(n);

QVector<AlarmRecord> news = AlarmManager::instance().ingest(ch, od, ctx);
if (!news.isEmpty()) {
    AlarmManager::instance().storeAndNotify(news);
    // 片段在报警后 2 秒才生成，路径由 ClipWriter 落盘后回填，此处不要读 videoPath
}

// 围栏判定（通道级，槽循环结束后一次；几何判定出违规才调，role 来自 FenceViolation）
alarms += AlarmManager::instance().ingestFenceAlarm(ch, det, ctx, timeNs, v.role);

// 登高守护（通道级；状态机进入 ALARM 的沿才调，guardId 是 Tracker 给的梯子身份，
// ctx.classNames 只放 "ladder_no_spotter"，det 取攀爬者框；见 src/business/guards/README.md）
alarms += AlarmManager::instance().ingestLadderAlarm(ch, det, ctx, timeNs, v.id);

// ClipWriter 后台线程（片段写完后；mp4 副本没写成时第三参传空串）
AlarmManager::instance().attachVideoClip(ids, rawClipPath, mp4Path);

// UI 侧
int unread = AlarmManager::instance().unacknowledgedCount();
AlarmManager::instance().acknowledgeAll();                 // 批量：不发 alarmStatusChanged
connect(&AlarmManager::instance(), &AlarmManager::alarmGenerated, ...);
connect(&AlarmManager::instance(), &AlarmManager::alarmStatusChanged, ...);  // 单条状态变更（Pad 消费）

// 退出时（src/main.cpp）
AlarmManager::instance().cleanOldData(30);
```

## 依赖关系
- `src/ai/yolo11/common.hpp`：`object_detect_result(_list)` 检测结果类型、时间戳字段。
- `src/base/config/ConfigManager.h`：`ingestFenceAlarm` 读 `geofence.throttleSeconds`
  （本模块已不持有任何类别名表，也不再读旧的 `alarm.classes`）。
- `src/business/database/alarm_dao.h`：`insertAlarms` / `updateVideoPath` / `updateStatus` / `markFalseAlarm` /
  `queryById` / `cleanOldAlarms`（本模块唯一的写库出口；`queryById` 只服务 `recordForId()`，
  为的是内存环形列表外的历史行也能标状态并推给 Pad）。
- `src/base/runtime_paths.h`：`alarmsDir()` —— 抓拍图与视频片段共用的媒体根目录。
- Qt：`QMutex`/`QVector`/`QMap`/信号槽；`AlarmRecord` 经 `qRegisterMetaType` 支持跨线程。

## 注意事项
- **时钟源**：限流窗口比较用 `steady_clock` 纳秒（`kAlarmThrottleNs = 2e9`），`lastAlarmTime_`
  存的也是 steady 纳秒。早期实现用 `results.time`（墙钟纳秒）相减，NTP 回拨会让差值变负、
  报警可被抑制数天；注释里"time 为毫秒"是文档误差，量纲本就一致。展示用的
  `timestamp/alarmTime` 仍由 `results.time/1e6` 换算成毫秒，并对非法值兜底为当前墙钟。
- **清理是双闸门**：`cleanOldData(days)` 先 `pruneAlarmMedia()` 再清库。判据本体在
  `alarm_media_prune.cpp`（root / 天数 / 上限 / "今天"全是入参，所以离线用例能直接造出
  "过期 + 超上限"，不必为验证写 4GB 文件）。媒体侧只认 `alarmsDir()/yyyyMMdd` 这种可解析为
  日期的目录（其它子目录一律不碰，`dispose/`、`fence-frames/` 也在其列）：
  ① 过期的整天**整目录删**（那时 DB 行同一天也没了）；② 删完仍超过 `4 GB` 就从最旧一天开始
  **只端大文件、保住 `*_thumb.jpg`**（sidecar 是 64x48、一千多字节，与整幅抓拍差两个数量级，
  留着才不会出现"列表里那条报警还在、点开无截图"）；③ 只有连缩略图都超上限，才回头整目录删。
  4 GB 目前是常量而非配置项。
- **DB 与文件不保证同步消失**：`cleanOldAlarms` 与 `pruneAlarmMedia` 各自独立执行，中途失败
  会留下"有记录无文件"的报警；详情对话框按"整幅 → sidecar 缩略图 → 截图已清理"三级回退，
  用缩略图兜底时窗口标题会写明"显示缩略图"。
- 报警列表是内存 FIFO：超 1000 条 `removeFirst` 淘汰最旧，`removeFirst` 为 O(n) 搬移。
  若某条报警已被挤出内存后才生成片段，内存侧改不到，但 DB 的 `video_path` 仍会更新。
- 线程安全：内部用 `QMutex` 保护；截图开关用 `std::atomic<bool>`。`attachVideoClip` 先解锁
  再写库；`DatabaseManager` 每线程独立连接，故后台线程 `new AlarmDAO` 安全。
- **`attachVideoClip` 的第三参（`.mp4` 副本）只用于转发、不入库**：`alarms.video_path` 与内存态的
  `AlarmRecord::videoPath` 至今存的仍是 Annex-B 裸流路径，详情对话框的"视频"行读的也是它。
  入库口径改成 mp4 会让历史数据的关联错位，也让国标/上传那套按裸流写的注释全部失真，所以不改。
  mp4 目前只有一个去处：**报警上行 url 档申报的那个地址**（浏览器/播放器打不开裸流，这才需要副本）。
- `acknowledged`/`videoPath` 为内存态，重启后以 DB 为准；截图 `imgPath` 由外部异步回填，可能短暂为空。
- **`SlotContext` 没有拥有权也不共享**：由解码器每帧在栈上构造、按槽传入，`AlarmManager` 只在调用期间
  读取，不缓存。因此 4 个解码器并发报警不会互相覆盖类别名表（旧实现把全局槽表写进单例，
  按通道配置后通道 3 会覆盖通道 0 的表，报警判定串频道）。
- `detections.frame_id` 存的是**产出该目标的槽下标**；围栏报警走 `ingestFenceAlarm`、
  登高守护走 `ingestLadderAlarm`，该列固定为 `-1`（两者都是通道级判定，不属于任何槽位）。
- `ingestFenceAlarm`/`ingestLadderAlarm` **不重复累计**统计（`totalDetections_`/`classCount_`
  已由同帧的 `ingest` 记过），它们只出记录与明细。
