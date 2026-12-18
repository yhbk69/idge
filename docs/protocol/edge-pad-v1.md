# Pad ↔ 边缘设备接口交接 v1

- 状态：**待边缘设备开发实现 / 联调**
- 日期：2026-12-17
- 适用：施工安全 Pad（`com.dl.iwatcher`）与现场边缘设备（内部代号 AI Box）
- 本文是 Pad 与边缘设备之间的**唯一协议标准**；`ws-v1.md`、`http-v1.md`、`update-v1.md` 已废弃。

---

## 1. 范围与通道矩阵

| 能力 | 通道 | 说明 |
|---|---|---|
| 双向自动登录同步、五态状态机同步、报警推送/更新/送达确认/断线补漏 | **WS** | 打开 App 即建链，销点不断链 |
| 报警处置、误报、已读、处置选项 | HTTP | Pad → 边缘设备 |
| 围栏列表、详情、草稿、下发、停用、删除 | HTTP | 不再使用 WS |
| 实时视频流列表、流状态 | HTTP | 画面由 Pad 直接播放 `liveUrl` |
| 设备状态、健康、能力 | HTTP | 不再使用 WS `power_level` |
| App 升级清单/下载 | HTTP | 不再使用 WS 升级消息 |
| 人员/工器具清点、施工计划、销点校验 | HTTP | 见 §11；销点成功后由边缘广播 WS `CHECKED_OUT` |

**硬性边界**：

- Pad 只连接现场边缘设备，**不直接访问云端**。
- WS 只传 JSON 小消息，**不传图片、视频、APK、二进制帧**。
- 报警证据、围栏画面、处置照片、视频流、APK 全部走 HTTP URL。
- 检测框已烧录在证据图片/视频中；边缘设备不下发、Pad 不绘制任何检测框坐标。

---

## 2. 通用约定

### 2.1 地址

- HTTP Base：`http://<edge-host>:<port>/api/`
- WS：`ws://<edge-host>:<port>/<ws-path>`
- 具体 host/port/路径硬编码在 Pad 的 `AppConfig` 中，界面只读；联调前以现场边缘设备为准。
- 现场地址：`ws://192.168.124.43:8900`、`http://192.168.124.43:8899/api/`；Mock 为 `ws://127.0.0.1:8899`、`http://127.0.0.1:8080/api/`。

### 2.2 编码与时间

- JSON UTF-8；HTTP 请求/响应 `Content-Type: application/json`（处置/清点为 `multipart/form-data`）。
- 时间统一 ISO-8601 带时区，例如 `2026-11-02T23:47:26+08:00`；时区 `Asia/Shanghai`。

### 2.3 鉴权

- 局域网固定设备，默认**不做 Token 鉴权**；WS 建链不做鉴权握手。
- 如启用 Token：HTTP Header `X-Device-Token`，Token 硬编码/随安装包下发，不进日志。
- 二维码签名与边缘设备鉴权是两套机制，不混用。

### 2.4 HTTP 响应信封

```json
{
  "code": 0,
  "message": "ok",
  "detail": null,
  "data": {}
}
```

- `code=0` 成功；非 0 业务错误。HTTP 状态码同时表达传输层结果。
- `message` 可直接展示给用户；`detail` 仅日志。
- 4xx 不自动重试；5xx/超时可人工重试。

| HTTP | code | 含义 |
|---|---|---|
| 400 | 2001 | 参数错误 |
| 401/403 | 1002 | 未授权 |
| 404 | 2002 | 对象不存在 |
| 409 | 2003 | 版本/状态冲突 |
| 409 | 2004 | 该摄像头已存在草稿 |
| 409 | 2005 | 版本状态不允许该操作 |
| 409 | 2006 | 该摄像头已有围栏，不能重复创建 |
| 422 | 4001 | 业务校验失败（围栏/清点/处置参数） |
| 500 | 3001 | 边缘设备内部错误 |
| 503 | 3002 | 设备/服务/流不可用 |
| 503 | 3003 | 存储/证据不可用 |
| 409 | 4091–4094 | 销点业务冲突，见 §11.4 |

### 2.5 `requestId` 规则

**只有 HTTP 写接口需要 `requestId`；所有 HTTP GET 不带 `requestId`；WS 完全不带 `requestId`。**

- Pad 为每次写操作生成 UUID 字符串，放在 JSON body 的 `requestId` 字段（multipart 放在 `payload` part 内）。
- 边缘设备按 `requestId → 已返回响应` 保存至少 24 小时：
  - 同一 `requestId` 重复提交 → 直接返回**第一次的结果**，不比较请求内容，不重复创建/修改；
  - 调用方不得把同一个 `requestId` 用于不同业务请求；边缘设备不做内容冲突检测；
  - 超时后 Pad 可能用同一 `requestId` 重试；边缘设备必须先查幂等表。
- 适用的写接口：
  - 报警：`POST /alarms/{id}/dispose`、`/false-alarm`、`/read`
  - 围栏：`POST /fences/save-draft`、`/{id}/apply`、`/{id}/disable`、`/{id}/delete-draft`
  - 清点：`POST /counts/person`、`/counts/tools`
  - 销点：`POST /tasks/{id}/checkout`

### 2.6 字段类型与阅读约定

本文所有 JSON 示例的字段类型、必填性和含义，统一见 **§13 字段字典**；示例只展示结构，不重复注释。

字段字典索引：§13.1 WS 连接/报警消息 · §13.2 报警对象 · §13.3 HTTP 报警 · §13.4–13.5 围栏 · §13.6 视频 · §13.7 设备/健康 · §13.8 升级 · §13.9 清点 · §13.10 施工计划/销点 · §13.11 取值汇总。

| 类型写法 | 含义 |
|---|---|
| `string` | UTF-8 字符串 |
| `string?` | 可为 `null` 或省略；仅用于可选字段 |
| `int` | 32 位整数 |
| `long` | 64 位整数 |
| `number` | JSON 数字（整数或小数） |
| `boolean` | `true` / `false` |
| `object` | JSON 对象 |
| `array<T>` | JSON 数组，元素类型为 T；空数组表示空集合 |

> 带有固定取值的字段在 JSON 中使用 `string`，具体取值写在字段说明中。
> 时间字段统一为 `string`，格式 ISO-8601（例 `2026-11-02T23:47:26+08:00`）；`requestId` 为 `string`（UUID 格式）；URL 字段为 `string`。

通用规则：

- **必填**：字段缺失或类型错误时，边缘设备返回 `400/2001`（HTTP）或 `error 2001`（WS）；Pad 不猜测。
- **可选**：字段可以省略或传 `null`；Pad 按“未提供”处理，不能用 `null` 清空本地已有值。
- **未知字段**：接收方必须忽略，不能因为多字段报错（便于后续扩展）。
- **命名**：WS、围栏、视频流、清点使用 `camelCase`；`GET /device/status` 使用 `snake_case`（见 §7.1）。
- **ID**：`alarmId`、`taskId`、`fenceId`、`cameraId`、`streamId`、`regionId` 均为字符串；`fenceId` 等由边缘设备分配且必须稳定，`regionId` 由 Pad 生成、边缘设备只透传。
- **数组字段**：`fences`、`streams`、`versions`、`regions`、`alarms` 等必须返回数组本身；空集合返回 `[]`，**不能省略字段**。Pad 收到缺失字段时会保留本地缓存而不是清空。
- **时间**：除清点的 `updatedAtMs` 外，所有时间字段都是 `timestamp`；`updatedAtMs` 是 Unix 毫秒。

---

## 3. WebSocket：连接、登录同步、状态机与报警

> 本节消息字段的类型/必填/含义见 §13.1–§13.2。

### 3.1 连接生命周期

```
Pad                                    边缘设备
 |  WS 建链（打开 App 即连，不依赖登录）   |
 |-------------------------------------->|
 |  session_sync {taskId?}               |
 |-------------------------------------->|
 |  session_state {loggedIn,qr,stage...} |
 |<--------------------------------------|
 |  [若已登录] sync_request {lastEventTime}|
 |-------------------------------------->|
 |  sync_result {alarms[],cursor}        |
 |<--------------------------------------|
 |  ping（每 30s）                       |
 |-------------------------------------->|
 |  pong                                 |
 |<--------------------------------------|
```

- Pad 在冷启动权限门禁通过后立即启动前台服务并连接硬编码地址（未登录在登录页即可建链）；**销点返回登录页后不断链**。
- **建链/重连后首先发送 `session_sync`**（不做 `hello`/`hello_ack` 版本或能力协商），先完成会话与阶段对齐：
  - 若对齐后处于已登录态（如边缘已登录、或 Pad 断连期间已本地扫码），再发送报警 `sync_request` 并补传待同步已读；
  - 若双方均未登录，保持在登录页并维持心跳，等待任一端扫码。
- 心跳：Pad 每 30s 发 `ping`，边缘设备回 `pong`；连续 1 次未收到 `pong`，Pad 主动关闭并重连。
- 重连退避：2s → 4s → 8s → 16s → 30s，之后固定 30s（可加 ±20% jitter）。
- 网络切换（Wi-Fi/热点/网线）立即触发重连；前台服务保活。
- 仅在停止前台服务时发 close（1000）。

### 3.2 统一信封（无 `v`、无 `requestId`）

```json
{
  "type": "alarm",
  "ts": "2026-11-02T23:47:26+08:00",
  "code": 0,
  "message": "ok",
  "data": {}
}
```

| 字段 | 类型 | 说明 |
|---|---|---|
| `type` | string | 消息类型，必填 |
| `ts` | string | ISO-8601 + 时区；Pad 发出的消息也带 |
| `code` | int | 0 成功；非 0 错误。推送成功时固定 0 |
| `message` | string | 可展示的错误信息；成功时 `ok` |
| `data` | object | 业务数据；无数据可省略 |

- `code` / `message`：服务端 → Pad 的消息必须带；Pad → 服务端的消息可省略（当前实现只带 `type/ts/data`）。
- **没有 `v`**，也**不再有 `hello`/`hello_ack`**；WS 不做版本协商/鉴权握手。
- **不再有 `requestId`**。WS 没有请求/响应配对；`sync_request` 与 `sync_result` 按类型和“单连接串行”关联。
- 未知 `type`：记录日志并忽略，不崩溃。

### 3.3 客户端 → 服务端

| type | 说明 | data |
|---|---|---|
| `ping` | 心跳 | — |
| `pong` | 对边缘设备 ping 的响应 | — |
| `session_sync` | 建链/重连后请求会话与阶段对齐 | `taskId`（未登录为 `null`） |
| `session_login` | Pad 扫码成功后通知边缘自动登录 | `source` (`PAD`), `stage`, `qr` |
| `workflow_stage` | Pad 切换作业阶段（不含 `CHECKED_OUT`） | `taskId`, `stage`, `source` (`PAD`), `updatedAt` |
| `sync_request` | 断线补漏（仅已登录态发送） | `lastAlarmId`, `lastEventTime`, `taskId` |
| `alarm_ack` | 报警送达确认（**不是处置完成**） | `alarmId`, `receivedAt` |

**`sync_request` 约束**：

- 同一连接同一时刻只允许一个 `sync_request` 在途。
- 边缘设备必须对每个 `sync_request` 返回**恰好一个** `sync_result`。
- `lastAlarmId` 可为 `null`（空库/首次连接）；`lastEventTime` 可为 `null`；`taskId` 为当前施工计划 ID。
- **不再携带** `countsSince`、`fenceVersions`。

**`alarm_ack` 约束**：

- 只表示“Pad 已收到”，不表示已读/已处置。
- 边缘设备**不要回复** `alarm_ack`。
- Pad 对实时推送和 `sync_result` 回放的报警都会 ack；ack 丢失不影响业务，边缘设备通过 `sync_result` 补发。

### 3.4 服务端 → 客户端

| type | 说明 |
|---|---|
| `pong` | 心跳响应 |
| `session_state` | `session_sync` 的唯一响应，返回当前会话与阶段 |
| `session_login` | 边缘扫码主动通知 Pad 自动登录（`source="EDGE"`），或回传确认 Pad 上报的 `session_login`（`source="PAD"`） |
| `workflow_stage` | 作业阶段变更通知（`EDGE` 变更 / `CHECKED_OUT` 销点终态 / `PAD` 回显确认） |
| `alarm` | 新报警推送 / 同步回放 |
| `alarm_update` | 报警部分更新（已读/处置/误报；字段可缺省） |
| `sync_result` | 补漏结果/游标，**只含报警** |
| `error` | 通用错误（无 `requestId`） |

### 3.5 `alarm` 推送

```json
{
  "type": "alarm",
  "ts": "2026-11-02T23:47:26+08:00",
  "code": 0,
  "message": "ok",
  "data": {
    "alarmId": "ALM-20261102-0087",
    "taskId": "BJ5-20261102-023",
    "type": "HELMET",
    "typeLabel": "未戴安全帽",
    "categoryLabel": "PPE违规",
    "status": "PENDING",
    "occurredAt": "2026-11-02T23:46:52+08:00",
    "updatedAt": "2026-11-02T23:47:26+08:00",
    "readAt": null,
    "confidence": 0.964,
    "rule": "安全帽检测 v2.4",
    "fenceVersion": "V2",
    "regionId": "RG-7F3A21C9",
    "modelVersion": "PPE-v2.4.1",
    "evidenceSnapshotUrl": "http://192.168.124.29:8899/evidence/ALM-20261102-0087/snap1.jpg",
    "clipUrl": "http://192.168.124.29:8899/evidence/ALM-20261102-0087/clip.mp4"
  }
}
```

约束：

- **证据图片只有一张**：`alarm.evidenceSnapshotUrl` 是单个字符串；无图/加载失败显示占位，不伪造。
- 报警视频可有可无：`alarm.clipUrl` 缺失/null 时 Pad 隐藏播放按钮；有视频时 Pad 只播放一遍、支持拖动和全屏。
- **不再使用 `evidence` 对象包裹**：不下发 `evidence.snapshotUrls`。
- **不下发检测框**；框已烧录在图片/视频里。
- `typeLabel`、`categoryLabel` 由边缘设备下发；Pad 不做本地类型映射。缺失时显示 `—`/空。
- **不再下发** `title`、`description`、`cameraId`、`cameraName`、`zoneId`、`zoneName`、`targetId`、`suggestion`、`clipDurationSec`。
- 围栏类报警（`INTRUSION`/`CROSS`）保留 `fenceVersion`、`regionId`，对应围栏版本 `regions[]` 中的区域；非围栏报警可省略。
- 同一 `alarmId` 的 `alarm`/`alarm_update` 以 `updatedAt` 合并；终态不回退、已读取最早时间、处置取较新记录。
- Pad 对全部待处置新报警（非工前清点/已销点阶段）统一触发提示音、强震动与手电筒短闪提醒（不区分级别）；边缘设备只需及时推送，不控制 Pad 的声光策略。

### 3.6 `alarm_update`

```json
{
  "type": "alarm_update",
  "ts": "2026-11-02T23:50:00+08:00",
  "code": 0,
  "message": "ok",
  "data": {
    "alarmId": "ALM-20261102-0087",
    "taskId": "BJ5-20261102-023",
    "status": "DISPOSED",
    "readAt": "2026-11-02T23:47:10+08:00",
    "dispose": {
      "measure": "已现场纠正",
      "remark": "现场已复核",
      "personId": "P-001",
      "personName": "张伟",
      "disposedAt": "2026-11-02T23:50:00+08:00",
      "photoUrls": ["http://192.168.124.29:8899/evidence/ALM-20261102-0087/dispose1.jpg"]
    },
    "updatedAt": "2026-11-02T23:50:00+08:00",
    "syncState": "UPLOADED"
  }
}
```

- **部分更新**：`status` / `readAt` / `dispose` / `evidenceSnapshotUrl` / `clipUrl` 都可缺省；缺省表示“未提供”，不能被当作 PENDING 或空值清空本地。
- `updatedAt` 必填，且必须反映本次变更；Pad 用它合并/排序和推进同步游标。
- 边缘设备侧查看只发 `readAt`；边缘设备侧处置/误报发 `status + dispose`。
- `dispose.measure` 是纯文本（选项 label），不是 code；照片只传 URL，不传二进制。
- 终态不能回退成 PENDING；较新 `disposeAt` 胜出；已读取最早 `readAt`。
- `syncState=UPLOADED` 表示边缘设备已把处置/证据上传服务器（由边缘设备负责）；Pad 只展示“边缘设备已接收/已上传”，不直连云端。

**报警视频延迟到达（`alarm_update`）**：

报警首帧的 `alarm` 通常只有图片 1 张，视频仍在录制，因此 `clipUrl` 可以为空/省略。视频录制完成后，边缘设备再发送一次 `alarm_update`：

```json
{
  "type": "alarm_update",
  "ts": "2026-11-02T23:47:32+08:00",
  "code": 0,
  "message": "ok",
  "data": {
    "alarmId": "ALM-20261102-0087",
    "taskId": "BJ5-20261102-023",
    "clipUrl": "http://192.168.124.29:8899/evidence/ALM-20261102-0087/clip.mp4",
    "updatedAt": "2026-11-02T23:47:32+08:00"
  }
}
```

- 该消息只需要 `alarmId`、`clipUrl`、`updatedAt`；不需要带 `status/readAt/dispose`。
- 如图片 URL 也需要更新，可同时带顶层 `evidenceSnapshotUrl`。
- 两个证据字段同样是“缺省=未提供”，不能用空字符串清空已有图片/视频。
- Pad 合并后会更新报警详情页媒体：图片不变，播放按钮随 `clipUrl` 出现；不需要重新进入页面。
- 视频最终不可用时，不要发送空的 `clipUrl`；保持缺省，Pad 继续只显示图片。

### 3.7 `sync_result`

```json
{
  "type": "sync_result",
  "ts": "2026-11-02T23:47:27+08:00",
  "code": 0,
  "message": "ok",
  "data": {
    "alarms": [],
    "cursor": {
      "lastAlarmId": "ALM-20261102-0090",
      "lastEventTime": "2026-11-02T23:47:26+08:00"
    }
  }
}
```

- **只返回报警**；不再有 `fenceChanges`、`counts`、`countsCursor`。
- `alarms[]` 使用 §3.5 的完整 alarm 快照结构（可含 `readAt`/`dispose`）。
- 空库也要返回 `alarms: []` 和游标（可 null）。
- Pad 按 `alarmId + updatedAt` 去重合并；保留本地已读/终态处置，不整行覆盖。
- 重复下发同一报警是安全的；Pad 必须幂等。

**同步语义（按 `updatedAt` 时间游标）**：

1. Pad 保存上次成功同步的 `cursor.lastEventTime`，重连时原样放入 `sync_request.lastEventTime`；首次连接为 `null`。`lastAlarmId` 只是辅助/展示字段，**服务端不参与过滤**；唯一过滤依据是 `lastEventTime`。
2. 边缘设备按 `taskId` 返回：
   - `lastEventTime == null`：该计划下的**全量报警**（即使同时带了 `lastAlarmId` 也按全量处理）；
   - `lastEventTime != null`：所有 `updatedAt >= lastEventTime` 的报警，包括**新增报警**和**旧报警的已读/处置/误报更新**；按 `updatedAt` 升序返回。使用 `>=` 是为了避免同一秒内的更新被漏掉；重复返回由 Pad 按 `alarmId + updatedAt` 幂等合并。
3. `cursor.lastEventTime` 返回本次查询时该 `taskId` 下所有报警的最大 `updatedAt`；没有报警时回传请求中的值（可为 `null`）。Pad 在整批报警合并完成后才保存该游标。
4. 边缘设备在报警被已读、处置、误报时必须更新该报警的 `updatedAt`；否则重连同步无法发现这次变更。
5. 断线期间的 `alarm_update` 不要求边缘设备排队补发；由下一次 `sync_result` 的全量/增量快照覆盖。

### 3.8 `error`

```json
{
  "type": "error",
  "ts": "2026-11-02T23:47:26+08:00",
  "code": 2001,
  "message": "未知消息类型",
  "data": {
    "detail": "type=foo"
  }
}
```

- WS `error` 不携带 `requestId`；用于连接/协议级错误。
- `2001` 消息格式/类型错误、`3001` 内部错误；Pad 记录日志，不崩溃。
- **不要**用 WS `error` 表达报警处置失败；处置失败走 HTTP 响应。

### 3.9 报警状态取值

| 状态 | 含义 |
|---|---|
| `PENDING` | 待处置（唯一未闭环状态） |
| `DISPOSED` | 已处置 |
| `FALSE_ALARM` | 误报 |

只接受上述三值；其他值按 `PENDING` 处理。Pad 不再识别 `ACKNOWLEDGED`/`DISPOSING`/`ARCHIVED` 等旧状态别名。

### 3.10 双向自动登录同步（`session_login` / `session_sync` / `session_state`）

1. **打开即连**：Pad 端在登录页即建立 WS 长连接，并在每次 `onOpen` 后立即发送 `session_sync`：
   ```json
   {
     "type": "session_sync",
     "ts": "2026-11-04T23:00:00+08:00",
     "data": { "taskId": null }
   }
   ```
   边缘设备必须回复恰好一条 `session_state`：
   ```json
   {
     "type": "session_state",
     "ts": "2026-11-04T23:00:00+08:00",
     "code": 0,
     "message": "ok",
     "data": {
       "loggedIn": true,
       "taskId": "202601211641114927023",
       "qr": { "issuedAt": "...", "expiresAt": "...", "person": {}, "plan": {} },
       "stage": "MONITORING",
       "updatedAt": "2026-11-04T23:05:00+08:00",
       "requestedTaskStatus": "IN_PROGRESS"
     }
   }
   ```
   未登录时 `loggedIn=false`、`taskId=null`、`qr=null`、`stage=null`；若请求携带了 `taskId`，`requestedTaskStatus` 返回边缘侧该计划状态（如 `IN_PROGRESS` / `CHECKED_OUT` / `ARCHIVED` / `null`）。
2. **任一端扫码、另一端自动登录**：
   - 扫码端按 [`qr-login-edge-v1.md`](qr-login-edge-v1.md) 完成完整校验（含生产环境有效期与 ECDSA 验签）后，向对端发送 `session_login`：
     ```json
     {
       "type": "session_login",
       "ts": "2026-11-04T23:00:00+08:00",
       "data": {
         "source": "PAD",
         "stage": "PRE_WORK",
         "qr": { "issuedAt": "...", "expiresAt": "...", "person": {}, "plan": {} }
       }
     }
     ```
   - WS 接收端**信任局域网对端**：对 `qr` 只执行 JSON 结构与计划时间窗口推导校验（`person.id`/`person.name`、`plan.taskId`、`totalPersonCount > 0`、可推导出 `start < end`），**不做 `issuedAt`/`expiresAt` 与 ECDSA 签名校验**。
   - 边缘设备收到 Pad 的 `session_login` 并激活会话后，向全体在线 WS 客户端广播同一 `session_login`（保留 `source: "PAD"`）作为确认，使 Pad 清除待同步缓存；边缘端本地扫码登录后同样向全体在线客户端广播 `session_login`（`source: "EDGE"`）。
   - 严禁将完整 `qr` 载荷写入普通日志。

### 3.11 五态作业状态机与视频分析启停（`workflow_stage`）

状态机覆盖工前清点、作业监护、工后清点、销点核对与已销点终态：

| 状态值 | 中文 | 边缘视频分析 | Pad 全屏报警提醒 | 允许变更方 |
|---|---|---|---|---|
| 未登录（`loggedIn=false`） | 待扫码登录 | **停止** | 禁止 | — |
| `PRE_WORK` | 工前清点 | **停止** | 静默落库 | Pad / 边缘 |
| `MONITORING` | 作业监护 | **开启** | 允许 | Pad / 边缘 |
| `POST_WORK` | 工后清点 | **停止** | 允许 | Pad / 边缘 |
| `CHECKOUT` | 销点核对 | **停止** | 允许 | Pad / 边缘 |
| `CHECKED_OUT` | 已销点（终态） | **停止** | 禁止 | **仅边缘**（销点成功后下发） |

```json
{
  "type": "workflow_stage",
  "ts": "2026-11-04T23:05:00+08:00",
  "code": 0,
  "message": "ok",
  "data": {
    "taskId": "202601211641114927023",
    "stage": "MONITORING",
    "source": "PAD",
    "updatedAt": "2026-11-04T23:05:00+08:00"
  }
}
```

- **视频分析启停唯一准则**：边缘设备仅在 `loggedIn == true && stage == "MONITORING"` 时开启视频分析；进入 `PRE_WORK`、`POST_WORK`、`CHECKOUT`、`CHECKED_OUT` 或未登录状态时必须立即停止视频分析。
- **双向同步**：边缘设备受理 Pad 的 `workflow_stage` 后更新状态与分析启停，并向全体 WS 客户端广播 `workflow_stage`（保留 `source: "PAD"`）；边缘设备侧主动切换阶段时广播 `source: "EDGE"`，Pad 自动跟随切页（不回发 WS）。
- **`CHECKED_OUT` 终态**：Pad 不主动发送 `CHECKED_OUT`；Pad 确认销点仍走 HTTP `POST /api/tasks/{taskId}/checkout` 校验，边缘校验通过后（或边缘侧自行销点后）将任务置为 `CHECKED_OUT`、停止视频分析、清除活跃会话并广播 `workflow_stage (stage="CHECKED_OUT", source="EDGE")`。Pad 收到后结束本地会话返回登录页，**保持 WS 长连接不断开**。

### 3.12 断线重连对齐规则

Pad 与边缘设备通过 `session_sync` → `session_state` 执行确定性对齐（**边缘为准 + Pad 断连期未送达操作重连补发 + `CHECKED_OUT` 终态不可逆**）：

1. 若边缘侧已就位新任务（`loggedIn=true` 且与 Pad `taskId` 不同，或 Pad 未登录）：Pad 自动登录并切换到边缘当前 `taskId` 与 `stage`。
2. 若边缘 `requestedTaskStatus` 为 `CHECKED_OUT`/`ARCHIVED` 或 `stage=CHECKED_OUT`：终态不可逆，Pad 立即清会话回登录页。
3. 若同任务下 Pad 存在断连期未确认的本地切阶段（`pendingStageSync=true`）且阶段不同：Pad 重连后自动补发 `workflow_stage`；否则以边缘 `stage` 为准。
4. 若 Pad 断连期本地扫码（`pendingLoginSync=true`）且边缘未登录（且该计划未销点）：Pad 重连后自动补发 `session_login`；否则以边缘未登录态为准清会话回登录页。

---

## 4. HTTP：报警

> 本节字段的类型/必填/含义见 §13.3。

### 4.1 `GET /api/dispose-options?alarmType=HELMET`

```json
{
  "code": 0,
  "message": "ok",
  "data": {
    "options": [
      {"id": 1, "label": "已现场纠正", "enabled": 1, "sortOrder": 1},
      {"id": 2, "label": "已提醒作业人员", "enabled": 1, "sortOrder": 2}
    ]
  }
}
```

- `enabled=0` 的选项禁用；按 `sortOrder` 排序；Pad 提交时发送选中的 `label` 文本。
- GET，**不带 `requestId`**。接口失败时 Pad 不伪造选项。

### 4.2 `POST /api/alarms/{alarmId}/dispose`

`Content-Type: multipart/form-data`

```text
payload = {
  "requestId": "uuid",
  "taskId": "BJ5-20261102-023",
  "measure": "已现场纠正",
  "remark": "现场已复核",
  "personId": "P-001",
  "personName": "张伟",
  "disposedAt": "2026-11-02T23:50:00+08:00"
}
photos = 0..5 张整改照片（jpg/png/webp，单张 ≤5MB）
```

```json
{
  "code": 0,
  "message": "ok",
  "data": {
    "alarmId": "ALM-20261102-0087",
    "status": "DISPOSED",
    "dispose": {
      "measure": "已现场纠正",
      "remark": "现场已复核",
      "personId": "P-001",
      "personName": "张伟",
      "disposedAt": "2026-11-02T23:50:05+08:00",
      "photoUrls": ["http://192.168.124.29:8899/evidence/ALM-20261102-0087/dispose1.jpg"]
    },
    "updatedAt": "2026-11-02T23:50:05+08:00",
    "syncState": "SUBMITTED"
  }
}
```

- `measure` 必填，来自 §4.1 选项 label；照片超过 5 张/单张超 5MB → `400 / 4001`。
- `syncState` 仅表示边缘设备的服务器同步状态：`SUBMITTED`（边缘已接收，上传服务器未完成）、`UPLOADED`（已上传服务器）、`FAILED`（上传失败）。Pad 只展示“边缘设备已接收/已上传”，不直连云端。
- 已处置/已误报的报警再次提交 → `409 / 2003`；Pad 以 `alarm_update` 为准。
- 重复 `requestId` 返回同一结果（§2.5）。

### 4.3 `POST /api/alarms/{alarmId}/false-alarm`

```json
{
  "requestId": "uuid",
  "taskId": "BJ5-20261102-023",
  "personId": "P-001",
  "personName": "张伟",
  "markedAt": "2026-11-02T23:52:00+08:00"
}
```

- 不要求处置措施；成功后状态为 `FALSE_ALARM`，并广播 `alarm_update`。
- 重复 `requestId` 返回同一结果；已终态再次标记 → `409 / 2003`。

### 4.4 `POST /api/alarms/{alarmId}/read`

```json
{
  "requestId": "uuid",
  "taskId": "BJ5-20261102-023",
  "readAt": "2026-11-02T23:47:10+08:00",
  "personId": "P-001",
  "personName": "张伟"
}
```

- 只在 Pad 第一次打开详情时上报；边缘设备保留**最早** `readAt`。
- 响应 `{alarmId, readAt, updatedAt}`；边缘设备通过 WS `alarm_update` 把已读同步给其他端。
- 接口失败时 Pad 保留本地已读并标记“待同步”，WS 重连后重试；不伪造已同步。

---

## 5. HTTP：围栏

> 本节字段的类型/必填/含义见 §13.4–§13.5。

### 5.1 数据模型

- **同一 `taskId + cameraId` 一个围栏**（`fenceId` 由边缘设备分配）；同一物理摄像头在不同施工计划下可以各自有一个独立围栏。
- 围栏由多条**版本行**组成；一个版本包含 **1–8 个围栏区域**（`regions[]`）。
- 同一 `taskId + cameraId` 同一时刻最多一条 `ACTIVE`、一条 `DRAFT`。
- 新版本只能来自“复制/编辑现有版本”；下发新草稿时旧生效版本自动转 `DISABLED`。
- `DISABLED` 是终态：不可编辑、不可删除、不可重新启用，只能复制。

### 5.2 围栏对象

`GET /fences` 的 `data.fences[]` 与 `GET /fences/{fenceId}` 的 `data.fence` 都是下面结构：

```json
{
  "fenceId": "FENCE-001",
  "taskId": "BJ5-20261102-023",
  "cameraId": "CAM-02",
  "streamId": "stream-02",
  "activeVersion": 3,
  "draftVersion": 4,
  "versions": [
    {
      "version": 4,
      "status": "DRAFT",
      "name": "轨行区带电区禁入围栏",
      "regions": [
        {"regionId": "RG-7F3A21C9", "shapeType": "POLYGON", "points": [[0.50,0.30],[0.88,0.28],[0.94,0.62],[0.82,0.80],[0.58,0.74],[0.46,0.50]], "ruleType": "INTRUSION"},
        {"regionId": "RG-3B9E5D27", "shapeType": "RECT", "points": [[0.10,0.10],[0.30,0.10],[0.30,0.25],[0.10,0.25]], "ruleType": "CROSS"}
      ],
      "frameUrl": null,
      "appliedAt": null,
      "createdAt": "2026-11-02T15:10:00+08:00",
      "updatedAt": "2026-11-02T15:10:00+08:00",
      "plan": {
        "taskId": "BJ5-20261102-023",
        "stationId": "ST-010",
        "stationName": "北京地铁 5 号线",
        "workType": "接触轨带电区检修",
        "startAt": "2026-11-02T23:00:00+08:00",
        "endAt": "2026-11-03T04:00:00+08:00"
      },
      "owner": {
        "id": "P-001",
        "name": "张伟",
        "role": "施工负责人",
        "unit": "北京地铁运营公司",
        "phone": "138****0000"
      }
    },
    {
      "version": 3,
      "status": "ACTIVE",
      "name": "轨行区带电区禁入围栏",
      "regions": [
        {"regionId": "RG-5C1D8A02", "shapeType": "POLYGON", "points": [[0.57,0.34],[0.88,0.30],[0.94,0.61],[0.84,0.79],[0.63,0.75],[0.52,0.51]], "ruleType": "INTRUSION"}
      ],
      "frameUrl": "http://192.168.124.29:8899/fence-frames/FENCE-001/v3.png",
      "appliedAt": "2026-11-02T15:46:20+08:00",
      "createdAt": "2026-11-02T15:20:00+08:00",
      "updatedAt": "2026-11-02T15:46:20+08:00",
      "plan": { "taskId": "BJ5-20261102-023", "stationId": "ST-010", "stationName": "北京地铁 5 号线", "workType": "接触轨带电区检修", "startAt": "2026-11-02T23:00:00+08:00", "endAt": "2026-11-03T04:00:00+08:00" },
      "owner": { "id": "P-001", "name": "张伟", "role": "施工负责人", "unit": "北京地铁运营公司", "phone": "138****0000" }
    }
  ]
}
```

字段约束：

- `fenceId`：边缘设备分配且稳定；唯一键是 `taskId + cameraId`，同一物理摄像头在不同 `taskId` 下是不同围栏。
- `activeVersion` / `draftVersion`：当前生效/草稿版本号，没有则为 `0`；`versions` 按版本号倒序。
- `version`：从 1 开始；保存/编辑草稿**不改变版本号**；复制/新建才按 `max+1` 分配（删除草稿后可能复用刚删除的版本号）。
- `status`：`ACTIVE`（生效）/ `DRAFT`（草稿）/ `DISABLED`（已停用）；同一围栏最多一个 ACTIVE + 一个 DRAFT。
- `regions`：1–8 个区域，顺序即界面上的“围栏 1..N”；`regionId` 由 Pad 生成、同一围栏内稳定且唯一，**边缘设备必须原样保存**。
- 每个区域：`shapeType` 为 `RECT`（4 点）或 `POLYGON`（3–20 点）；顶点归一化 0–1；Pad 负责闭合/自交校验；`ruleType` 仅 `INTRUSION`（闯入）/ `CROSS`（越界），同一版本可混合。
- `regionId` 必填，由 Pad 生成；缺失、为空、重复或非法 → `422 / 4001`，边缘设备**不生成、不改写**。Pad 删除区域后不复用其 ID。
- `plan` / `owner`：版本保存时的施工计划与负责人**快照**（`owner.id` 必填）；不随时间变化。
- `frameUrl`：**边缘设备渲染好全部区域的一张合成生效画面 PNG 的 HTTP 链接**；仅 `ACTIVE`/`DISABLED` 可能有值，`DRAFT` 恒为 `null`。Pad 直接显示，不自行绘制；缺失/加载失败显示“画面不可用”，不伪造。
- `GET /fences` 返回的 `data.taskId` 必须与请求一致；缺少 `fences` 字段视为响应残缺，Pad 不会清空本地缓存。

### 5.3 路由

#### `GET /api/fences?taskId=...`

GET，不带 `requestId`。

```json
{
  "code": 0,
  "message": "ok",
  "data": {
    "taskId": "BJ5-20261102-023",
    "fences": [ /* 围栏对象，含 versions */ ]
  }
}
```

- 只返回该 `taskId` 下的围栏；无围栏返回 `fences: []`。
- Pad 在进入首页/围栏页、操作失败后重新拉取；**没有 `fence_changed` 推送**，边缘设备侧修改在 Pad 下次进入页面时可见。

#### `GET /api/fences/{fenceId}`

GET，不带 `requestId`。

```json
{
  "code": 0,
  "message": "ok",
  "data": {
    "fence": { /* 围栏对象 */ },
    "versions": [ /* 与 fence.versions 相同，按版本号倒序 */ ]
  }
}
```

- `fenceId` 不存在 → `404 / 2002`。
- `versions` 只是 `fence.versions` 的拷贝；两者不一致时以 `fence` 为准。

#### `POST /api/fences/save-draft`

写接口，body 必须带 `requestId`。

```json
{
  "requestId": "uuid",
  "taskId": "BJ5-20261102-023",
  "cameraId": "CAM-01",
  "streamId": "stream-01",
  "name": "通道一围栏",
  "regions": [
    {"regionId": "RG-7F3A21C9", "shapeType": "RECT", "points": [[0.16,0.20],[0.47,0.20],[0.47,0.44],[0.16,0.44]], "ruleType": "INTRUSION"}
  ],
  "plan": { "taskId": "BJ5-20261102-023", "stationName": "宋家庄站", "workType": "轨行区综合检修", "startAt": "2026-11-02T23:30:00+08:00", "endAt": "2026-11-03T02:00:00+08:00" },
  "owner": { "id": "05-0101", "name": "张伟", "role": "SITE_LEAD" }
}
```

- 新建围栏：不带 `fenceId`；边缘设备分配 `fenceId` 并生成 `version=1` 草稿。同一 `taskId + cameraId` 已有草稿 → `409 / 2004`；已有围栏但无草稿 → `409 / 2006`。
- 编辑草稿：带 `fenceId` 且该围栏已有 DRAFT，版本号不变，`frameUrl` 仍为 `null`。
- 复制版本：带 `fenceId` + `sourceVersion`，且该围栏没有 DRAFT；边缘设备生成 `version = max+1` 的新草稿；已有草稿 → `2004`；缺 `sourceVersion` → `2005`。
- **状态组合**：
  - 带 `fenceId`、无 `sourceVersion`、有 DRAFT：编辑草稿；
  - 带 `fenceId`、无 `sourceVersion`、无 DRAFT：`2005`（没有可编辑草稿）；
  - 带 `fenceId` + `sourceVersion`、无 DRAFT：复制新草稿；
  - 带 `fenceId` + `sourceVersion`、有 DRAFT：`2004`；
  - `fenceId` 不存在：`2002`；`cameraId` 与围栏不一致：`2006`。
- `regions` 为 0 个或超过 8 个、形状/点数/坐标/规则非法、`regionId` 缺失/重复 → `422 / 4001`。
- 保存/下发响应为**扁平结果**，不含形状；边缘设备不得改写 Pad 的 `regionId`。
- 成功响应：

```json
{
  "code": 0,
  "message": "ok",
  "data": {
    "fenceId": "FENCE-001",
    "version": 1,
    "status": "DRAFT",
    "updatedAt": "2026-11-02T15:28:00+08:00"
  }
}
```

#### `POST /api/fences/{fenceId}/apply`

```json
{
  "requestId": "uuid",
  "version": 4
}
```

```json
{
  "code": 0,
  "message": "ok",
  "data": {
    "fenceId": "FENCE-001",
    "version": 4,
    "status": "ACTIVE",
    "appliedAt": "2026-11-02T15:29:00+08:00",
    "frameUrl": "http://192.168.124.29:8899/fence-frames/FENCE-001/v4.png"
  }
}
```

- 只有 `DRAFT` 可下发；下发后原 `ACTIVE` 自动转 `DISABLED`。非草稿 → `409 / 2005`。
- **`frameUrl` 必填**；缺失时 Pad 按失败处理（提示“边缘设备未返回生效画面”），不本地伪造画面。
- 边缘设备必须根据该版本的 `regions[]` 渲染一张合成 PNG，并通过 `frameUrl` 提供。

#### `POST /api/fences/{fenceId}/disable`

```json
{
  "requestId": "uuid",
  "version": 4
}
```

```json
{
  "code": 0,
  "message": "ok",
  "data": {
    "fenceId": "FENCE-001",
    "version": 4,
    "status": "DISABLED",
    "disabledAt": "2026-11-02T15:32:00+08:00"
  }
}
```

- 只有 `ACTIVE` 可停用；停用是终态，无“重新启用”命令。非生效版本 → `409 / 2005`。

#### `POST /api/fences/{fenceId}/delete-draft`

```json
{
  "requestId": "uuid",
  "version": 5
}
```

```json
{
  "code": 0,
  "message": "ok",
  "data": {
    "fenceId": "FENCE-001",
    "version": 5,
    "deleted": true
  }
}
```

- 只有 `DRAFT` 可删除；删除后下次复制可按 `max+1` 复用该版本号，以服务端返回为准。非草稿 → `409 / 2005`。

### 5.4 幂等与一致性

- 所有写接口按 §2.5 处理 `requestId`；同一 `requestId` 重发不得重复创建版本。
- 状态/版本以边缘设备为准；Pad 操作成功后更新本地 Room，操作失败后重新 `GET /fences` 对账。
- 不提供 `fence_changed` 推送；Pad 不按本地 `version/status` 自行推断服务端状态。

---

## 6. HTTP：实时视频

> 本节字段的类型/必填/含义见 §13.6。

### 6.1 `GET /api/streams?taskId=...`

GET，不带 `requestId`。

```json
{
  "code": 0,
  "message": "ok",
  "data": {
    "taskId": "BJ5-20261102-023",
    "streams": [
      {
        "streamId": "stream-01",
        "name": "通道一",
        "cameraId": "CAM-01",
        "liveUrl": "rtsp://192.168.124.29:554/stream1",
        "liveProtocol": "RTSP",
        "playbackUrl": "http://192.168.124.29:8899/playback/stream1.m3u8",
        "playbackProtocol": "HLS",
        "snapshotUrl": "http://192.168.124.29:8899/snapshot/stream1.jpg",
        "status": "ONLINE",
        "expiresAt": "2026-11-03T02:00:00+08:00"
      }
    ]
  }
}
```

- `liveProtocol`：`RTSP` 或 `HLS`（Mock 演示可用 `HTTP`）；`playbackProtocol`：`HLS` 或 `MP4`。Pad 用 Media3/ExoPlayer 直接播放。
- `liveUrl`：`status=ONLINE` 时必须为非空；`status=OFFLINE/ERROR` 时允许为空/null。
- `liveProtocol`：`liveUrl` 非空时必填；空或未知值时 Pad 显示“协议不支持”，不启动播放器、不崩溃。
- `status`：`ONLINE` / `OFFLINE` / `ERROR`；`expiresAt` 可为 null。
- Pad 播放决策顺序：`status != ONLINE` → 显示通道状态占位；`liveUrl` 为空 → “无实时地址”；`liveProtocol` 不支持 → “协议不支持”；否则创建播放器。
- **无 `stream_start` / `stream_stop`**：流由边缘设备持续产出，Pad 只在页面打开播放器，离开页面释放。
- Pad 最多同时播 2 路实时流（性能约束）；4 路通道中未配置的显示占位。
- 流地址过期/失败：Pad 显示错误/重试，不黑屏、不伪造。
- 没有 WS 推送；Pad 进入视频页/围栏页时拉取，重新进入页面即刷新。

### 6.2 `GET /api/streams/{streamId}/status`

GET，不带 `requestId`。

```json
{
  "code": 0,
  "message": "ok",
  "data": {
    "streamId": "stream-01",
    "status": "ONLINE",
    "error": null
  }
}
```

- 用于诊断/按需查询；Pad 当前以播放器错误为准，不强制轮询。
- `streamId` 不存在 → `404 / 2002`。

---

## 7. HTTP：设备状态与健康

> 本节字段的类型/必填/含义见 §13.7。

### 7.1 `GET /api/device/status`

GET，不带 `requestId`。字段为 **snake_case**。

```json
{
  "code": 0,
  "message": "ok",
  "data": {
    "device_id": "EDGE-05-007",
    "online": true,
    "battery": 78,
    "temperature_c": 46,
    "cpu_usage": 37.5,
    "npu_usage": 52.3,
    "mem_total_mb": 8192,
    "mem_used_mb": 4940,
    "disk_total_gb": 128,
    "disk_used_gb": 79.4,
    "sys_version": "EdgeOS 2.6.1",
    "uptime_s": 93784,
    "model_version": "PPE-v2.4.1",
    "firmware_version": "EdgeOS 2.6.1",
    "cameras": [
      {"camera_id": "CAM-01", "name": "通道一", "online": true, "stream_count": 1},
      {"camera_id": "CAM-02", "name": "通道二", "online": true, "stream_count": 1}
    ],
    "last_seen_at": "2026-11-02T23:47:26+08:00"
  }
}
```

- `cpu_usage` / `npu_usage`：百分比 0–100；`mem_*`：MB；`disk_*`：GB；`uptime_s`：秒。
- `cameras[].name` 为边缘设备下发的通道名称（如“通道一”），Pad 直接展示；不使用安装位置。
- 只返回实际字段；Pad 对缺失字段显示“—”。
- 没有 WS `power_level`。设备页在打开时拉取，保留手动“刷新”按钮；不做后台轮询。

### 7.2 `GET /api/health`

GET，不带 `requestId`。

```json
{
  "code": 0,
  "message": "ok",
  "data": {
    "ok": true,
    "serverTime": "2026-11-02T23:47:26+08:00",
    "wsClients": 1,
    "uptimeSec": 123456,
    "capabilities": {
      "fence": {"polygon": true, "versions": true, "regions": true, "maxRegions": 8},
      "stream": {"list": true, "status": true, "playback": true, "startStop": false},
      "count": {"person": true, "tools": true, "faces": true, "toolCloseups": true},
      "checkout": false
    }
  }
}
```

- 用于“设备与链路”页的连接状态/延迟/诊断。
- 围栏/视频/清点/销点能力标志统一放这里；报警能力（推送、单图证据、不下发检测框）是固定契约，不做协商。

---

## 8. HTTP：App 升级

> 本节字段的类型/必填/含义见 §13.8。

### 8.1 `GET /api/app/update/manifest`

GET，不带 `requestId`。

```text
GET /api/app/update/manifest?packageName=com.dl.iwatcher&currentVersionCode=1&currentVersionName=1.0.0&deviceModel=Redmi%20Pad%202%20Pro&abi=arm64-v8a&channel=site
```

```json
{
  "code": 0,
  "message": "ok",
  "data": {
    "available": true,
    "checkedAt": "2026-11-02T10:05:00+08:00",
    "manifest": {
      "versionCode": 2,
      "versionName": "1.1.0",
      "minSupportedVersionCode": 1,
      "mandatory": false,
      "packageName": "com.dl.iwatcher",
      "apkUrl": "http://192.168.124.29:8899/api/app/update/download/2",
      "sha256": "9f2c...",
      "sizeBytes": 12345678,
      "signatureSha256": "ab12...",
      "releaseNotes": "修复围栏版本冲突；优化视频重连。",
      "publishedAt": "2026-11-02T09:00:00+08:00"
    },
    "reason": null
  }
}
```

- `available=false` 时 `manifest=null`，`reason` 可为 `NO_UPDATE` / `CLOUD_UNREACHABLE` / `CACHE_EMPTY`。
- 不阻塞报警/视频/处置；检查失败只提示。

### 8.2 `GET /api/app/update/download/{versionCode}`

- `Content-Type: application/vnd.android.package-archive`
- 支持 `Range: bytes=start-`，返回 `206 Partial Content`；不支持时返回 200。
- 响应头带 `Content-Length`、`X-Checksum-Sha256`、`X-Apk-Version-Code`。
- **`apkUrl` 必须是边缘设备本地地址**；Pad 校验 host，拒绝云端地址/跨 host 跳转。
- Pad 校验顺序：包名 → 禁止降级 → 文件大小 → SHA-256 → APK 内包名/versionCode → 签名证书 SHA-256 → 交给系统安装器。
- 不再使用 WS `app_update_check/result/available/status`；诊断状态上报默认不实现。

---

## 9. 媒体与静态资源 URL

| 资源 | 路径示例 | 要求 |
|---|---|---|
| 报警证据图 | `GET /evidence/{alarmId}/snap1.jpg` | 边缘设备本地 URL；Pad 直接 Glide 加载，不下载 |
| 报警证据视频 | `GET /evidence/{alarmId}/clip.mp4` | 支持 Range；Pad 只播一遍、可拖动、可全屏 |
| 围栏生效画面 | `GET /fence-frames/{fenceId}/v{n}.png` | PNG；边缘设备渲染的合成图；DRAFT 无画面 |
| 处置整改照片 | `GET /evidence/{alarmId}/dispose1.jpg` | 边缘设备保存/回传的 URL；Pad 只展示 |
| 实时视频 | `liveUrl`（RTSP/HLS） | Pad 用 Media3 播放；无 start/stop |
| 历史回放 | `playbackUrl`（HLS/MP4） | 支持 Range（MP4） |
| 抓拍图 | `snapshotUrl` | 静态图片 URL；Pad 当前只展示，不做抓拍控制 |
| APK | `/api/app/update/download/{versionCode}` | 支持 Range |

- 所有 URL 必须是边缘设备本地 host（与 HTTP Base 同 host/port，或明确声明的局域网地址）。
- 如启用 Token，证据/媒体 URL 也要可访问；不要把 Token 拼在日志/页面显示。

---

## 10. 明确移除的 WS 消息（不要实现）

以下消息已从协议删除，边缘设备**不需要实现**；Pad 也不会发送/处理：

- 围栏：`fence_list`、`fence_get`、`fence_save_draft`、`fence_apply`、`fence_disable`、`fence_delete_draft`、`fence_list_result`、`fence_result`、`fence_changed`
- 视频：`stream_list`、`stream_status`、`stream_list_result`、`stream_status_result`、`streams_list`、`get_streams`
- 设备：`power_level`
- 升级：`app_update_check`、`app_update_result`、`app_update_available`、`app_update_status`
- 清点：`count_update`；`sync_result` 中的 `counts` / `countsCursor`
- 建链：`hello`、`hello_ack`（建链后直接发 `sync_request`，不做版本/能力协商）
- 旧协议：`set_fence`、旧 `ack`、`LegacyWsAdapter` 相关消息

`sync_result` 只保留 `alarms[]` 和 `cursor`。

---

## 11. 附录：清点、施工计划、销点（HTTP，保持现有契约）

> 本节字段的类型/必填/含义见 §13.9–§13.10。

### 11.1 清点上传

`POST /api/counts/person`、`POST /api/counts/tools`

`multipart/form-data`：

```text
payload = {
  "requestId": "uuid",
  "taskId": "BJ5-20261102-023",
  "type": "PERSON|TOOL",
  "phase": "BEFORE|AFTER",
  "source": "PAD",
  "operatorId": "05-0101",
  "operatorName": "张伟",
  "capturedAt": "2026-11-02T19:30:00+08:00",
  "photoCount": 2
}
photos = 1..9 张（jpg/png/webp，单张 ≤5MB）
```

响应 `data`：

```json
{
  "countId": "CNT-20261102-0001",
  "requestId": "uuid",
  "taskId": "BJ5-20261102-023",
  "type": "PERSON",
  "phase": "BEFORE",
  "count": 14,
  "photoUrls": ["http://edge/evidence/CNT-20261102-0001/photo1.jpg"],
  "faces": [{"personId": "P-001", "faceUrl": "http://edge/evidence/CNT-20261102-0001/face1.jpg"}],
  "capturedAt": "2026-11-02T19:30:00+08:00",
  "updatedAt": "2026-11-02T19:30:03+08:00",
  "updatedAtMs": 1793619003000,
  "source": "PAD",
  "operatorId": "05-0101",
  "operatorName": "张伟"
}
```

- 人员：`count == faces.length`；`personId` 唯一、非空。
- 工器具：`items[] = [{category, count}]`，类别唯一、数量 ≥0；`toolCloseups[]` 可选。
- `countId`、`updatedAt`、`updatedAtMs` 以边缘设备为准；`updatedAtMs` 用于合并与增量同步 `since`（毫秒时间戳）。
- 同一 `requestId` 重复提交直接返回首次结果（幂等规则见 §2.5，边缘设备不做内容冲突检测）。
- 阶段约束：须先完成工前人员与工器具两项清点后才允许进入作业监护与工后清点；一旦存在工后清点记录（`AFTER`），工前记录锁定，禁止返回工前或再次提交工前清点（`BEFORE`）。
- 缺少 `taskId/requestId/phase`、照片数量/大小/格式错误 → `400 / 4001`。

### 11.2 清点历史

`GET /api/counts?taskId=...&type=PERSON|TOOL&phase=BEFORE|AFTER&since=<updatedAtMs>&limit=200`

GET，不带 `requestId`。用于进入/恢复工前清点、工后清点、清点详情或销点核对页，以及 WS 建链/重连与远端阶段变更后，从边缘设备补偿拉取该施工计划下的清点记录（含 `source="EDGE"` 边缘设备主动发起的清点）。

查询参数（字段类型与必填性见 §13.9.3）：

- `taskId`（必填）：施工计划 ID；缺失返回 `400 / 2001`。
- `type`、`phase`（可选）：按 `PERSON|TOOL`、`BEFORE|AFTER` 过滤；Pad 当前只传 `taskId`（及可选 `since`），一次拉取当前施工计划记录并在本地按 `(type, phase)` 分组与合并。
- `since`（可选，Unix 毫秒）：增量游标；Pad 传入本地缓存记录的最大 `updatedAtMs`（`> 0` 时携带），边缘设备只返回 `updatedAtMs > since` 的记录（严格大于，避免边界重复拉取）。
- `limit`（可选）：默认 `200`，建议范围 `1–500`；`since`/`limit` 非数字等格式错误返回 `400 / 4001`。

响应 `data`（字段详情见 §13.9.2）：

```json
{
  "code": 0,
  "message": "ok",
  "detail": null,
  "data": {
    "items": [
      {
        "countId": "CNT-20261102-0002",
        "requestId": null,
        "taskId": "BJ5-20261102-023",
        "type": "TOOL",
        "phase": "BEFORE",
        "count": 22,
        "photoUrls": ["http://192.168.124.43:8899/evidence/CNT-20261102-0002/photo1.jpg"],
        "items": [
          {"category": "扳手", "count": 4},
          {"category": "安全帽", "count": 12},
          {"category": "手电", "count": 6}
        ],
        "capturedAt": "2026-11-02T19:31:10+08:00",
        "updatedAt": "2026-11-02T19:31:12+08:00",
        "updatedAtMs": 1793619072000,
        "source": "EDGE",
        "operatorId": "",
        "operatorName": "边缘设备"
      },
      {
        "countId": "CNT-20261102-0001",
        "requestId": "uuid",
        "taskId": "BJ5-20261102-023",
        "type": "PERSON",
        "phase": "BEFORE",
        "count": 14,
        "photoUrls": ["http://192.168.124.43:8899/evidence/CNT-20261102-0001/photo1.jpg"],
        "faces": [
          {"personId": "P-001", "faceUrl": "http://192.168.124.43:8899/evidence/CNT-20261102-0001/face1.jpg"}
        ],
        "capturedAt": "2026-11-02T19:30:00+08:00",
        "updatedAt": "2026-11-02T19:30:03+08:00",
        "updatedAtMs": 1793619003000,
        "source": "PAD",
        "operatorId": "05-0101",
        "operatorName": "张伟"
      }
    ],
    "nextCursor": null
  }
}
```

- `items` 按 `updatedAtMs` 倒序（同毫秒按 `countId` 倒序）；无新增或无记录时必须返回 `items: []`、`nextCursor: null`，**不可省略 `items` 字段**。
- `items[]` 中单条记录结构与 §11.1 一致，同时覆盖 `PERSON`（含 `faces[]`）与 `TOOL`（含 `items[]` 及可选 `toolCloseups[]`）；已由 HTTP 拉取，不再通过 WS `sync_result` 或 `count_update` 推送。
- Pad 合并规则：按 `countId`（或非空 `requestId`）去重合并入库；同 `(type, phase)` 存在多次清点时以 `updatedAtMs` 较新者（同毫秒取 `countId` 较大者）作为当前有效基准，同时保留本地拍摄照片路径缓存。
- Pad 当前按 `limit` 默认值（200）单次拉取、暂不翻页消费 `nextCursor`，边缘设备默认返回覆盖全部最新记录即可。

### 11.3 施工计划

- `GET /api/tasks?from=&to=&stationId=`
- `GET /api/tasks/{taskId}`
- `GET /api/tasks/{taskId}/archive`：返回 `{taskId, alarms, counts, disposals, fenceVersions, archivedAt}`。
- 均为 GET，不带 `requestId`。

### 11.4 销点

`POST /api/tasks/{taskId}/checkout`

```json
{
  "requestId": "uuid",
  "operatorId": "05-0101",
  "personBeforeCountId": "CNT-...",
  "personAfterCountId": "CNT-...",
  "toolBeforeCountId": "CNT-...",
  "toolAfterCountId": "CNT-..."
}
```

- 成功返回 `{taskId, status:"CHECKED_OUT", checkedOutAt, countIds}`，同时边缘设备停止视频分析、清空当前活跃会话并广播 WS `workflow_stage {taskId, stage:"CHECKED_OUT", source:"EDGE", updatedAt}`。
- 错误：`4091` 四类记录不完整；`4092` 人员身份不一致；`4093` 工器具类别/数量不一致；`4094` 存在待处置报警。
- 本地条件：四类有效记录齐全、人员身份集合一致、工器具类别+数量一致、无待处置报警。
- 边缘设备未提供销点接口（404）或校验失败时，Pad 直接提示失败并保持原状态，不得伪造销点成功。

---

## 12. 验收清单（边缘设备侧）

### 12.1 WS

- [ ] 建链后（包括未登录态）Pad 立即发送 `session_sync`，边缘设备回复且只回复一个 `session_state`；不实现 `hello`/`hello_ack`。
- [ ] 已登录态对齐后 Pad 发送 `sync_request`，每个 `sync_request` 返回且只返回一个 `sync_result`（只含 `alarms` + `cursor`）。
- [ ] 任一端扫码登录可通过 `session_login` 透传完整 `qr` 使对端自动登录；WS 接收端仅校验结构与计划时间推导，不校验签名/有效期，且不将 `qr` 写入普通日志。
- [ ] `workflow_stage` 支持 `PRE_WORK`/`MONITORING`/`POST_WORK`/`CHECKOUT` 双向同步，且**仅 `MONITORING` 开启视频分析**，其余阶段与未登录态均停止视频分析。
- [ ] `POST /tasks/{id}/checkout` 成功后（或边缘端发起销点后）广播 `workflow_stage (CHECKED_OUT)`，Pad 退回登录页但保持 WS 长连接不断链。
- [ ] 信封**没有 `v`、没有 `requestId`**。
- [ ] `ping` 30 秒内返回 `pong`；不返回时 Pad 会断开重连。
- [ ] 断线期间旧报警被已读/处置/误报后，重连 `sync_result` 必须包含该报警（依据 `lastEventTime` 时间游标），且 `updatedAt` 已更新。
- [ ] `alarm` 推送顶层包含 `evidenceSnapshotUrl`（单张）与可选 `clipUrl`，不使用 `evidence` 包裹；含 `type/typeLabel/categoryLabel/status/updatedAt`。
- [ ] `alarm_update` 支持部分字段；终态不回退、已读取最早、处置取较新。
- [ ] 视频延迟到达时，`alarm_update` 只带 `clipUrl`（可选 `evidenceSnapshotUrl`）和 `updatedAt`；Pad 合并且不清空图片。
- [ ] `alarm_ack` 不回复。
- [ ] 未知 `type` 返回 `error 2001` 或忽略；不能崩溃。

### 12.2 HTTP 报警

- [ ] `GET /dispose-options` 不带 `requestId`，返回 `id/label/enabled/sortOrder`。
- [ ] `POST /alarms/{id}/dispose` 支持 multipart，0–5 张照片、单张 ≤5MB，`measure` 必填。
- [ ] `POST /false-alarm`、`POST /read` 的 body 带 `requestId`；重复 `requestId` 返回同一结果。
- [ ] 已终态再次处置/误报返回 `409 / 2003`。

### 12.3 围栏

- [ ] `GET /fences?taskId=` 返回 `{taskId, fences[]}`；无围栏返回空数组。
- [ ] `save-draft` 支持新建/编辑/复制；版本规则、2004/2005/2006/4001 正确。
- [ ] `apply` 返回 `frameUrl`；旧 ACTIVE 自动 DISABLED。
- [ ] `disable` 是终态；`delete-draft` 只删草稿。
- [ ] 所有写接口 body 带 `requestId`；重复请求直接返回首次结果，不重复创建版本。
- [ ] `frameUrl` 是边缘设备渲染的合成 PNG；DRAFT 为 null。

### 12.4 视频/设备/升级

- [ ] `GET /streams` 返回 `liveUrl/liveProtocol/playbackUrl/playbackProtocol/snapshotUrl/status/expiresAt`。
- [ ] 无 `stream_start/stop`；流地址可播放（RTSP/HLS）。
- [ ] `GET /device/status` 字段完整；`GET /health` 返回能力标志。
- [ ] `GET /app/update/manifest` 返回清单；`apkUrl` 为本地地址；下载支持 Range。
- [ ] 所有 GET 不带 `requestId`。

### 12.5 Mock 自测说明（Pad 侧使用，不是边缘设备验收）

`tools/mock-aibox` 是 **Pad 团队在没有真实边缘设备时使用的本地 Mock**，不是边缘设备实现，也不是边缘设备的验收脚本。

- `server.py` 在开发机上模拟本协议的 WS/HTTP 行为，供 Pad 页面联调。
- `test_*.py` 是 Pad 团队对 Mock 的冒烟测试，验证“Mock 是否符合本文”；它们不会测试真实边缘设备的代码。
- 边缘设备团队可以把 `tools/mock-aibox/samples/` 的报文当作示例，把 Mock 当作参考行为，但**实现依据是本文第 1–11 节和 §13 字段字典**，不是 Mock 的具体代码。
- 边缘设备验收应使用真实边缘设备 + Pad，或边缘设备团队自己的测试客户端；不要把 `test_*.py` 通过当作边缘设备验收通过。

启动方式、场景和测试脚本说明见 `tools/mock-aibox/README.md`。

---

## 13. 字段字典

> 本节给出所有 JSON 对象的字段类型、必填性和含义。JSON 示例见对应章节；`string?` 表示可为 `null` 或省略。
> “必填”字段缺失时，边缘设备返回参数错误（HTTP `400/2001`，WS `error 2001`）；“可选”字段缺失表示未提供，不能用 `null` 清空本地已有值。

### 13.0 HTTP 响应信封

| 字段 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `code` | int | 是 | `0` 成功；非 0 业务错误，见 §2.4 |
| `message` | string | 是 | 可直接展示的错误信息；成功为 `ok` |
| `detail` | string? | 否 | 仅用于日志/诊断，不展示给用户 |
| `data` | object | 条件 | 成功时通常有；无数据的接口可为 `null`/省略 |

### 13.1 WebSocket

#### 13.1.1 统一信封

| 字段 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `type` | string | 是 | 消息类型，见 §3.3/§3.4 |
| `ts` | string | 是 | 发送方时间；用于日志/排序，不做业务时钟 |
| `code` | int | 条件 | 服务端→Pad 必填；Pad→服务端可省略；`0` 成功 |
| `message` | string | 条件 | 服务端→Pad 必填；Pad→服务端可省略；可展示的错误信息 |
| `data` | object | 否 | 消息业务数据；无数据可省略 |

#### 13.1.2 `ping` / `pong`

无 `data` 字段。收到 `ping` 回 `pong`；收到 `pong` 清零心跳计数。

#### 13.1.2a `session_sync.data`

| 字段 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `taskId` | string? | 否 | Pad 本地当前施工计划 ID；未登录传 `null` |

#### 13.1.2b `session_state.data`

| 字段 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `loggedIn` | boolean | 是 | 边缘当前是否存在活跃施工登录会话 |
| `taskId` | string? | 条件 | `loggedIn=true` 时必填，当前活跃施工计划 ID |
| `qr` | object? | 条件 | `loggedIn=true` 时必填，完整原始二维码 JSON 对象 |
| `stage` | string? | 条件 | `loggedIn=true` 时必填，当前阶段：`PRE_WORK`/`MONITORING`/`POST_WORK`/`CHECKOUT` |
| `updatedAt` | string? | 否 | 最近会话/阶段变更时间 |
| `requestedTaskStatus` | string? | 否 | 对应 `session_sync.taskId` 在边缘的状态（`IN_PROGRESS`/`CHECKED_OUT`/`ARCHIVED`/`COMPLETED`） |

#### 13.1.2c `session_login.data`

| 字段 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `source` | string | 是 | 发起端：`PAD` / `EDGE` |
| `stage` | string? | 否 | 初始阶段，缺省 `PRE_WORK`；不允许为 `CHECKED_OUT` |
| `qr` | object | 是 | 完整二维码 JSON 对象（接收端只做结构与时间窗口推导校验） |

#### 13.1.2d `workflow_stage.data`

| 字段 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `taskId` | string | 是 | 施工计划 ID |
| `stage` | string | 是 | 五态：`PRE_WORK`/`MONITORING`/`POST_WORK`/`CHECKOUT`/`CHECKED_OUT` |
| `source` | string | 是 | 发起端：`PAD` / `EDGE` |
| `updatedAt` | string | 是 | 阶段变更时间 |

#### 13.1.3 `sync_request.data`

| 字段 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `lastAlarmId` | string? | 否 | 辅助/展示字段；首次连接为 `null`；服务端**不用于过滤** |
| `lastEventTime` | string? | 否 | **主游标**：上次成功同步的 `cursor.lastEventTime`；首次为 `null` |
| `taskId` | string | 是 | 当前施工计划 ID；边缘设备只返回该计划的报警 |

#### 13.1.4 `sync_result.data`

| 字段 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `alarms` | array<Alarm> | 是 | `updatedAt >= lastEventTime` 的新增/更新报警；首次同步返回全量；无数据返回 `[]`，不能省略 |
| `cursor` | object | 是 | 同步游标 |
| `cursor.lastAlarmId` | string? | 否 | 辅助/展示字段；可为最后一条报警 ID |
| `cursor.lastEventTime` | string? | 是 | 本次查询时该任务所有报警的最大 `updatedAt`；下次 `sync_request` 原样带回 |

#### 13.1.5 `alarm_ack.data`

| 字段 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `alarmId` | string | 是 | 已收到的报警 ID |
| `receivedAt` | string | 是 | Pad 收到报警的时间 |

`alarm_ack` 只表示送达；边缘设备**不要回复**，也不要改报警状态。

#### 13.1.6 `error`

| 字段 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `code` | int | 是 | **信封层**；`2001/3001`，见 §2.4 |
| `message` | string | 是 | **信封层**；可展示的错误信息 |
| `data` | object | 否 | 错误详情 |
| `data.detail` | string? | 否 | 仅日志用；错误码/信息不要重复放进 `data` |

> `error` 的 `code/message` 与其它 WS 消息一样在信封层，不在 `data` 内；`data` 只放补充信息。

### 13.2 报警对象

#### 13.2.1 `alarm`（完整快照）

| 字段 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `alarmId` | string | 是 | 全局唯一报警 ID，例 `ALM-20261102-0087` |
| `taskId` | string | 是 | 所属施工计划 ID |
| `type` | string | 是 | 报警类型 code，例 `HELMET`、`INTRUSION` |
| `typeLabel` | string | 是 | 类型中文标签，由边缘设备下发 |
| `categoryLabel` | string | 是 | 分类中文标签，由边缘设备下发 |
| `status` | string | 是 | 报警状态：待处置（PENDING）、已处置（DISPOSED）、误报（FALSE_ALARM） |
| `occurredAt` | string | 是 | 报警发生时间 |
| `updatedAt` | string | 是 | 快照更新时间；同一 `alarmId` 合并依据；**已读/处置/误报等任何变更都必须更新** |
| `readAt` | string? | 否 | 最早已读时间；未读为 `null`/省略 |
| `confidence` | number? | 否 | 置信度，范围 0–1 |
| `rule` | string? | 否 | 触发的检测规则名称/版本 |
| `fenceVersion` | string? | 否 | 围栏报警对应的版本号，例 `V2` |
| `regionId` | string? | 否 | 围栏报警对应的区域 ID；非围栏报警省略 |
| `modelVersion` | string? | 否 | 模型版本，例 `PPE-v2.4.1` |
| `evidenceSnapshotUrl` | string | 是 | 报警证据图片 URL（只有一张）；无图/加载失败由 Pad 显示占位 |
| `clipUrl` | string? | 否 | 报警视频 URL；无视频为 `null`/省略；建议支持 HTTP Range |
| `dispose` | object? | 否 | 终态报警可携带处置记录，见 §13.2.3 |

约束：不再下发 `title`、`description`、`cameraId/cameraName`、`zoneId/zoneName`、`targetId`、`suggestion`、`clipDurationSec`；证据字段直接放在 `alarm` 顶层，不使用 `evidence` 包裹。

#### 13.2.2 `alarm_update`

| 字段 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `alarmId` | string | 是 | 要更新的报警 ID |
| `taskId` | string? | 否 | 所属施工计划；缺省用 Pad 当前会话 |
| `status` | string? | 条件 | 报警状态：待处置（PENDING）、已处置（DISPOSED）、误报（FALSE_ALARM）；`status`、`readAt`、`dispose`、`evidenceSnapshotUrl`、`clipUrl` 至少提供一个 |
| `readAt` | string? | 条件 | 已读时间；边缘设备保留最早值 |
| `dispose` | object? | 条件 | 处置/误报记录，见 §13.2.3 |
| `evidenceSnapshotUrl` | string? | 条件 | 报警图片 URL；首帧已下发时通常不再携带 |
| `clipUrl` | string? | 条件 | 报警视频 URL；视频录制完成后补充下发 |
| `updatedAt` | string | 是 | 更新时间；合并/排序依据；必须反映本次变更 |
| `syncState` | string? | 否 | 边缘设备同步状态：`SUBMITTED`（已接收）/`UPLOADED`（已上传）/`FAILED`；`LOCAL` 仅 Pad 内部使用，边缘不返回 |

**部分更新**：未出现的字段表示“未提供”，不能当作空值清空本地。

#### 13.2.3 `dispose`

| 字段 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `measure` | string | 条件 | 处置措施文本（选项 label）；`DISPOSED` 时必填，`FALSE_ALARM` 可为空 |
| `remark` | string? | 否 | 补充说明 |
| `personId` | string? | 否 | 处置人/误报人工号或人员 ID |
| `personName` | string? | 否 | 处置人/误报人姓名 |
| `disposedAt` | string | 条件 | 处置/误报时间；终态时必填 |
| `photoUrls` | array<string> | 否 | 整改照片 URL；Pad 提交时最多 5 张 |

### 13.3 HTTP 报警

#### 13.3.1 `GET /dispose-options`

查询参数：`alarmType`（string?，可选；用于返回该报警类型的处置选项）。

`options[]`：

| 字段 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `id` | long | 是 | 选项稳定 ID |
| `label` | string | 是 | 展示文本，也是提交时的 `measure` |
| `enabled` | int | 否 | `0` 禁用，`1` 启用；缺省 `1` |
| `sortOrder` | int | 否 | 排序值，越小越前；缺省按数组顺序 |

#### 13.3.2 `POST /alarms/{alarmId}/dispose`

`multipart/form-data`，两个 part：

| part | 类型 | 必填 | 说明 |
|---|---|---|---|
| `payload` | object (JSON part) | 是 | 处置数据，字段见下表 |
| `photos` | file part | 否 | 0–5 张，jpg/png/webp，单张 ≤5MB |

`payload` 字段：

| 字段 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `requestId` | string | 是 | 幂等键 |
| `taskId` | string | 是 | 所属施工计划 ID |
| `measure` | string | 是 | 处置措施文本，来自选项 label |
| `remark` | string? | 否 | 补充说明 |
| `personId` | string? | 否 | 处置人工号/人员 ID |
| `personName` | string? | 否 | 处置人姓名 |
| `disposedAt` | string | 是 | 处置时间 |

响应 `data`：

| 字段 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `alarmId` | string | 是 | 报警 ID |
| `status` | string | 是 | 处置后状态：固定为已处置（DISPOSED） |
| `dispose` | object | 是 | 处置记录，见 §13.2.3 |
| `updatedAt` | string | 是 | 边缘设备处理时间 |
| `syncState` | string | 是 | 同步状态：已接收待上传（SUBMITTED）、已上传服务器（UPLOADED）、上传失败（FAILED） |

#### 13.3.3 `POST /alarms/{alarmId}/false-alarm`

请求 body：

| 字段 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `requestId` | string | 是 | 幂等键 |
| `taskId` | string | 是 | 所属施工计划 ID |
| `personId` | string? | 否 | 误报人工号/人员 ID |
| `personName` | string? | 否 | 误报人姓名 |
| `markedAt` | string | 是 | 误报时间 |

响应 `data`：

| 字段 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `alarmId` | string | 是 | 报警 ID |
| `status` | string | 是 | 误报状态：固定为误报（FALSE_ALARM） |
| `disposedAt` | string? | 否 | 误报时间 |
| `updatedAt` | string | 是 | 边缘设备处理时间 |

#### 13.3.4 `POST /alarms/{alarmId}/read`

请求 body：

| 字段 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `requestId` | string | 是 | 幂等键 |
| `taskId` | string | 是 | 所属施工计划 ID |
| `readAt` | string | 是 | 已读时间；边缘设备保留最早值 |
| `personId` | string? | 否 | 阅读人工号/人员 ID |
| `personName` | string? | 否 | 阅读人姓名 |

响应 `data`：

| 字段 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `alarmId` | string | 是 | 报警 ID |
| `readAt` | string | 是 | 生效的最早已读时间 |
| `updatedAt` | string | 是 | 边缘设备处理时间 |

### 13.4 围栏对象

#### 13.4.1 `fence`

| 字段 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `fenceId` | string | 是 | 边缘设备分配、稳定；同一 `taskId + cameraId` 一个围栏 |
| `taskId` | string | 是 | 所属施工计划 ID |
| `cameraId` | string | 是 | 摄像头 ID |
| `streamId` | string | 是 | 对应视频流 ID |
| `activeVersion` | int | 是 | 当前 ACTIVE 版本号；没有为 `0` |
| `draftVersion` | int | 是 | 当前 DRAFT 版本号；没有为 `0` |
| `versions` | array<Version> | 是 | 全部版本，按版本号倒序；见 §13.4.2 |

#### 13.4.2 `fence.versions[]`

| 字段 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `version` | int | 是 | 版本号，从 1 开始；保存/编辑草稿不改变版本号 |
| `status` | string | 是 | 围栏版本状态：生效（ACTIVE）、草稿（DRAFT）、已停用（DISABLED） |
| `name` | string | 是 | 围栏名称；Pad 保存时默认使用摄像头名称，UI 不展示 |
| `regions` | array<Region> | 是 | 1–8 个区域，见 §13.4.3 |
| `frameUrl` | string? | 否 | 边缘设备渲染的合成生效画面 PNG；DRAFT 必须为 `null` |
| `appliedAt` | string? | 否 | 下发生效时间；DRAFT 为 `null` |
| `createdAt` | string | 是 | 版本创建时间 |
| `updatedAt` | string | 是 | 版本更新时间 |
| `plan` | object | 是 | 保存时的施工计划快照，见 §13.4.4 |
| `owner` | object | 是 | 保存时的负责人快照，见 §13.4.5 |

#### 13.4.3 `region`

| 字段 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `regionId` | string | 是 | Pad 生成、同一围栏内稳定唯一；边缘设备必须原样保存；缺失/重复 → 4001 |
| `shapeType` | string | 是 | 区域形状：矩形（RECT，4 点）或多边形（POLYGON，3–20 点） |
| `points` | array<array<number>> | 是 | 顶点数组，每点 `[x, y]`；坐标归一化 0–1；按顺序连接并闭合 |
| `ruleType` | string | 是 | 判定类型：闯入（INTRUSION）或越界（CROSS）；同版本可混合 |

#### 13.4.4 `plan`

| 字段 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `taskId` | string | 是 | 施工计划 ID |
| `stationId` | string? | 否 | 车站 ID |
| `stationName` | string? | 否 | 车站名称 |
| `workType` | string? | 否 | 作业类型 |
| `startAt` | string? | 否 | 计划开始时间 |
| `endAt` | string? | 否 | 计划结束时间 |

#### 13.4.5 `owner`

| 字段 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `id` | string | 是 | 负责人人员 ID |
| `name` | string | 是 | 负责人姓名 |
| `role` | string? | 否 | 角色，例 `SITE_LEAD` / `施工负责人` |
| `unit` | string? | 否 | 单位 |
| `phone` | string? | 否 | 电话（可脱敏） |

### 13.5 围栏 HTTP

| 接口 | 字段 | 类型 | 必填 | 说明 |
|---|---|---|---|---|
| `GET /fences` | `taskId` (query) | string | 是 | 施工计划 ID |
| `GET /fences` | `data.taskId` | string | 是 | 与请求一致 |
| `GET /fences` | `data.fences` | array<fence> | 是 | 无围栏返回 `[]`，不能省略 |
| `GET /fences/{fenceId}` | `fenceId` (path) | string | 是 | 围栏 ID |
| `GET /fences/{fenceId}` | `data.fence` | fence | 是 | 围栏对象 |
| `GET /fences/{fenceId}` | `data.versions` | array<Version> | 是 | 与 `fence.versions` 相同 |
| `POST /fences/save-draft` | `requestId` | string | 是 | 幂等键 |
| `POST /fences/save-draft` | `fenceId` | string? | 条件 | 新建省略；编辑/复制必填 |
| `POST /fences/save-draft` | `taskId` | string | 是 | 施工计划 ID |
| `POST /fences/save-draft` | `cameraId` | string | 是 | 摄像头 ID |
| `POST /fences/save-draft` | `streamId` | string | 是 | 视频流 ID |
| `POST /fences/save-draft` | `name` | string | 是 | 围栏名称，非空 |
| `POST /fences/save-draft` | `regions` | array<Region> | 是 | 1–8 个区域 |
| `POST /fences/save-draft` | `plan` | object | 是 | 施工计划快照，见 §13.4.4 |
| `POST /fences/save-draft` | `owner` | object | 是 | 负责人快照，见 §13.4.5 |
| `POST /fences/save-draft` | `sourceVersion` | int? | 条件 | 复制版本时必填；新建/编辑草稿省略 |
| `POST /fences/{id}/apply` | `requestId` | string | 是 | 幂等键 |
| `POST /fences/{id}/apply` | `version` | int | 是 | 要下发的 DRAFT 版本号 |
| `POST /fences/{id}/disable` | `requestId` | string | 是 | 幂等键 |
| `POST /fences/{id}/disable` | `version` | int | 是 | 要停用的 ACTIVE 版本号 |
| `POST /fences/{id}/delete-draft` | `requestId` | string | 是 | 幂等键 |
| `POST /fences/{id}/delete-draft` | `version` | int | 是 | 要删除的 DRAFT 版本号 |
| `save-draft` 响应 `data` | `fenceId` | string | 是 | 围栏 ID |
| `save-draft` 响应 `data` | `version` | int | 是 | 版本号 |
| `save-draft` 响应 `data` | `status` | string | 是 | 草稿状态：固定为草稿（DRAFT） |
| `save-draft` 响应 `data` | `updatedAt` | string | 是 | 更新时间 |
| `apply` 响应 `data` | `fenceId` | string | 是 | 围栏 ID |
| `apply` 响应 `data` | `version` | int | 是 | 版本号 |
| `apply` 响应 `data` | `status` | string | 是 | 生效状态：固定为生效（ACTIVE） |
| `apply` 响应 `data` | `appliedAt` | string | 是 | 生效时间 |
| `apply` 响应 `data` | `frameUrl` | string | 是 | 合成画面 PNG；缺失按失败处理 |
| `disable` 响应 `data` | `fenceId` | string | 是 | 围栏 ID |
| `disable` 响应 `data` | `version` | int | 是 | 版本号 |
| `disable` 响应 `data` | `status` | string | 是 | 停用状态：固定为已停用（DISABLED） |
| `disable` 响应 `data` | `disabledAt` | string | 是 | 停用时间 |
| `delete-draft` 响应 `data` | `fenceId` | string | 是 | 围栏 ID |
| `delete-draft` 响应 `data` | `version` | int | 是 | 版本号 |
| `delete-draft` 响应 `data` | `deleted` | boolean | 是 | 固定 `true` |

### 13.6 视频流

#### 13.6.1 `stream`

| 字段 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `streamId` | string | 是 | 流 ID，稳定 |
| `name` | string | 是 | 通道名称，例 `通道一` |
| `cameraId` | string | 是 | 摄像头 ID |
| `liveUrl` | string? | 条件 | `status=ONLINE` 时必填非空；`OFFLINE/ERROR` 时可为空/null |
| `liveProtocol` | string? | 条件 | 实时协议：RTSP 或 HLS（Mock 演示可用 HTTP）；`liveUrl` 非空时必填；未知值 Pad 按“协议不支持”处理 |
| `playbackUrl` | string? | 否 | 历史回放地址 |
| `playbackProtocol` | string? | 否 | 回放协议：HLS 或 MP4 |
| `snapshotUrl` | string? | 否 | 抓拍/封面图片 URL |
| `status` | string | 是 | 流状态：在线（ONLINE）、离线（OFFLINE）、异常（ERROR） |
| `expiresAt` | string? | 否 | 地址过期时间；不过期可为 `null` |

`GET /streams` 的查询参数 `taskId`（string，必填）；`data` 包含 `taskId`（string，必填）和 `streams`（array<stream>，必填；无流返回 `[]`）。
`GET /streams/{streamId}/status` 的 `data` 包含 `streamId`（string，必填）、`status`（string，必填；在线 ONLINE、离线 OFFLINE、异常 ERROR）、`error`（string?，可选）。

### 13.7 设备状态与健康

#### 13.7.1 `GET /device/status` 的 `data`

| 字段 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `device_id` | string | 是 | 边缘设备 ID |
| `online` | boolean | 是 | 设备是否在线 |
| `battery` | int | 是 | 电量百分比 0–100 |
| `temperature_c` | number | 否 | 温度（摄氏度） |
| `cpu_usage` | number | 否 | CPU 使用率 0–100 |
| `npu_usage` | number | 否 | NPU 使用率 0–100 |
| `mem_total_mb` | int | 否 | 内存总量 MB |
| `mem_used_mb` | int | 否 | 内存使用 MB |
| `disk_total_gb` | number | 否 | 磁盘总量 GB |
| `disk_used_gb` | number | 否 | 磁盘使用 GB |
| `sys_version` | string | 否 | 系统固件版本 |
| `uptime_s` | long | 否 | 连续运行秒数 |
| `model_version` | string | 否 | AI 模型版本 |
| `firmware_version` | string | 否 | 固件版本 |
| `cameras` | array<Camera> | 否 | 摄像头列表 |
| `last_seen_at` | string | 否 | 最近上报时间 |

`Camera`：

| 字段 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `camera_id` | string | 是 | 摄像头 ID |
| `name` | string | 是 | 通道名称 |
| `online` | boolean | 是 | 是否在线 |
| `stream_count` | int | 否 | 该摄像头流数量 |

#### 13.7.2 `GET /health` 的 `data`

| 字段 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `ok` | boolean | 是 | 服务是否正常 |
| `serverTime` | string | 是 | 边缘设备当前时间 |
| `wsClients` | int | 否 | 当前 WS 客户端数 |
| `uptimeSec` | long | 否 | 服务运行秒数 |
| `capabilities` | object | 是 | 能力标志（报警能力为固定契约，不在此协商） |

`capabilities`：

| 字段 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `fence.polygon` | boolean | 否 | 是否支持多边形围栏 |
| `fence.versions` | boolean | 否 | 是否支持版本历史 |
| `fence.regions` | boolean | 否 | 是否支持多区域 |
| `fence.maxRegions` | int | 否 | 最大区域数，当前 8 |
| `stream.list` | boolean | 否 | 是否支持流列表 |
| `stream.status` | boolean | 否 | 是否支持流状态 |
| `stream.playback` | boolean | 否 | 是否支持回放 |
| `stream.startStop` | boolean | 否 | 必须为 `false`（不支持启停） |
| `count.person` | boolean | 否 | 是否支持人员清点 |
| `count.tools` | boolean | 否 | 是否支持工器具清点 |
| `count.faces` | boolean | 否 | 是否返回人脸特写 |
| `count.toolCloseups` | boolean | 否 | 是否返回工器具特写 |
| `checkout` | boolean | 否 | 是否支持销点 |

### 13.8 App 升级

#### 13.8.1 `GET /app/update/manifest` 查询参数

| 参数 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `packageName` | string | 是 | 当前包名，例 `com.dl.iwatcher` |
| `currentVersionCode` | int | 是 | 当前 versionCode |
| `currentVersionName` | string | 是 | 当前版本名 |
| `deviceModel` | string | 是 | 设备型号 |
| `abi` | string | 是 | 主 ABI，例 `arm64-v8a` |
| `channel` | string | 是 | 渠道，当前 `site` |

#### 13.8.2 响应 `data`

| 字段 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `available` | boolean | 是 | 是否有可用更新 |
| `checkedAt` | string | 是 | 检查时间 |
| `manifest` | object? | 条件 | `available=true` 时必填 |
| `reason` | string? | 否 | 升级不可用原因：无更新（NO_UPDATE）、云端不可达（CLOUD_UNREACHABLE）、缓存为空（CACHE_EMPTY）、APK 不可用（APK_UNAVAILABLE） |

`manifest`：

| 字段 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `versionCode` | int | 是 | 新版本 versionCode，必须大于当前 |
| `versionName` | string | 是 | 新版本名 |
| `minSupportedVersionCode` | int | 是 | 最低支持版本；低于它时强制更新 |
| `mandatory` | boolean | 是 | 是否强制更新 |
| `packageName` | string | 是 | 包名，必须与当前一致 |
| `apkUrl` | string | 是 | 边缘设备本地下载地址，不能是云端地址 |
| `sha256` | string | 是 | APK SHA-256（64 位十六进制） |
| `sizeBytes` | long | 是 | APK 字节数 |
| `signatureSha256` | string? | 否 | 签名证书 SHA-256；建议提供 |
| `releaseNotes` | string? | 否 | 更新说明 |
| `publishedAt` | string? | 否 | 发布时间 |

#### 13.8.3 `GET /app/update/download/{versionCode}` 响应头

| Header | 类型 | 必填 | 说明 |
|---|---|---|---|
| `Content-Type` | string | 是 | `application/vnd.android.package-archive` |
| `Content-Length` | long | 是 | APK 字节数 |
| `X-Checksum-Sha256` | string | 否 | APK SHA-256 |
| `X-Apk-Version-Code` | int | 否 | APK versionCode |
| `Range` 请求 | string | 否 | `bytes=start-`；支持时返回 `206` |

### 13.9 清点

#### 13.9.1 上传 `payload`

| 字段 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `requestId` | string | 是 | 幂等键 |
| `taskId` | string | 是 | 施工计划 ID |
| `type` | string | 是 | 清点类型：人员（PERSON）或工器具（TOOL） |
| `phase` | string | 是 | 清点阶段：工前（BEFORE）或工后（AFTER） |
| `source` | string | 是 | 来源：Pad 发起（PAD）或边缘设备发起（EDGE） |
| `operatorId` | string? | 否 | 操作人员工号 |
| `operatorName` | string? | 否 | 操作人员姓名 |
| `capturedAt` | string | 是 | 拍照时间 |
| `photoCount` | int | 是 | 本次照片数量 1–9 |

`photos` part：1–9 张，jpg/png/webp，单张 ≤5MB。

#### 13.9.2 清点记录 `data`

| 字段 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `countId` | string | 是 | 边缘设备分配的清点 ID |
| `requestId` | string? | 否 | 对应上传请求；边缘设备发起时可为空 |
| `taskId` | string | 是 | 施工计划 ID |
| `type` | string | 是 | 清点类型：人员（PERSON）或工器具（TOOL） |
| `phase` | string | 是 | 清点阶段：工前（BEFORE）或工后（AFTER） |
| `count` | int | 是 | 人员总数 / 工器具总数 |
| `photoUrls` | array<string> | 是 | 上传照片 URL |
| `faces` | array<Face> | 条件 | 人员清点必填 |
| `items` | array<ToolItem> | 条件 | 工器具清点必填 |
| `toolCloseups` | array<ToolCloseup> | 否 | 工器具特写 |
| `capturedAt` | string | 是 | 拍照时间 |
| `updatedAt` | string | 是 | 记录更新时间 |
| `updatedAtMs` | long | 是 | 更新时间 Unix 毫秒，用于增量拉取 |
| `source` | string | 是 | 来源：Pad 发起（PAD）或边缘设备发起（EDGE） |
| `operatorId` | string? | 否 | 操作人员工号 |
| `operatorName` | string? | 否 | 操作人员姓名 |

`Face`：`personId`（string，必填，唯一非空）、`faceUrl`（string，必填）。
`ToolItem`：`category`（string，必填，类别唯一）、`count`（int，必填，≥0）。
`ToolCloseup`：`category`（string，必填）、`url`（string，必填）。

#### 13.9.3 `GET /counts` 查询与响应

查询参数：

| 参数 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `taskId` | string | 是 | 施工计划 ID |
| `type` | string? | 否 | 清点类型：人员（PERSON）或工器具（TOOL） |
| `phase` | string? | 否 | 清点阶段：工前（BEFORE）或工后（AFTER） |
| `since` | long? | 否 | 只返回 `updatedAtMs` 大于该值的记录 |
| `limit` | int? | 否 | 默认 200，建议上限 500 |

响应 `data`：`items`（array<清点记录>，必填）、`nextCursor`（string?，可选）。

### 13.10 施工计划与销点

#### 13.10.1 `GET /tasks` 的 `items[]`

查询参数：`from`（timestamp?）、`to`（timestamp?）、`stationId`（string?）。响应 `data` 包含 `items`（array<object>，必填）和 `nextCursor`（string?，可选）。`GET /tasks/{taskId}` 返回字段同 `items[]`，可额外带原始 `plan` 对象。

| 字段 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `taskId` | string | 是 | 施工计划 ID |
| `stationId` | string? | 否 | 车站 ID |
| `stationName` | string? | 否 | 车站名称 |
| `workType` | string? | 否 | 作业类型 |
| `startAt` | string? | 否 | 计划开始 |
| `endAt` | string? | 否 | 计划结束 |
| `status` | string | 是 | 计划状态：施工中（IN_PROGRESS）、已销点（CHECKED_OUT）、已归档（ARCHIVED）、已完成（COMPLETED） |
| `totalPersonCount` | int | 否 | 计划总人数 |

#### 13.10.2 `GET /tasks/{taskId}/archive` 的 `data`

| 字段 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `taskId` | string | 是 | 施工计划 ID |
| `alarms` | array<alarm> | 是 | 报警摘要/快照 |
| `counts` | array<清点记录> | 是 | 清点记录 |
| `disposals` | array<Disposal> | 是 | 处置记录，见下方 |
| `fenceVersions` | array<FenceVersionSummary> | 是 | 围栏版本摘要，见下方 |
| `archivedAt` | string | 是 | 归档时间 |

`alarms` 为报警摘要时，`evidenceSnapshotUrl`/`clipUrl`/`dispose` 可省略；实时 `alarm` 推送仍必须带 `evidenceSnapshotUrl`。

`Disposal`：

| 字段 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `alarmId` | string | 是 | 对应报警 ID |
| `measure` | string | 条件 | 处置措施；误报可为空 |
| `remark` | string? | 否 | 备注 |
| `personId` | string? | 否 | 处置人 ID |
| `personName` | string? | 否 | 处置人姓名 |
| `disposedAt` | string | 是 | 处置/误报时间 |
| `photoUrls` | array<string> | 否 | 整改照片 URL |

`FenceVersionSummary`：

| 字段 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `fenceId` | string | 是 | 围栏 ID |
| `version` | int | 是 | 版本号 |
| `status` | string | 是 | 围栏版本状态：生效（ACTIVE）、草稿（DRAFT）、已停用（DISABLED） |
| `regions` | array<Region> | 是 | 区域列表，见 §13.4.3 |

#### 13.10.3 `POST /tasks/{taskId}/checkout`

请求：

| 字段 | 类型 | 必填 | 说明 |
|---|---|---|---|
| `requestId` | string | 是 | 幂等键 |
| `operatorId` | string | 是 | 销点人工号 |
| `personBeforeCountId` | string | 是 | 人员工前清点 ID |
| `personAfterCountId` | string | 是 | 人员工后清点 ID |
| `toolBeforeCountId` | string | 是 | 工器具工前清点 ID |
| `toolAfterCountId` | string | 是 | 工器具工后清点 ID |

响应 `data`：`taskId`（string，必填）、`status`（string，固定 `CHECKED_OUT`）、`checkedOutAt`（timestamp，必填）、`countIds`（array<string>，必填）。

错误：`4091` 四类记录不完整；`4092` 人员身份不一致（`missingPersonIds/extraPersonIds`）；`4093` 工器具类别/数量不一致（`diffs`）；`4094` 存在待处置报警（`alarmIds`）。

### 13.11 取值汇总

> 本表只汇总固定取值与业务含义；具体字段类型见字段所在小节。

| 字段类别 | 允许值 | 业务含义 |
|---|---|---|
| 报警状态 | `PENDING` / `DISPOSED` / `FALSE_ALARM` | 待处置/已处置/误报；只接受这三个值 |
| 围栏版本状态 | `ACTIVE` / `DRAFT` / `DISABLED` | 生效/草稿/已停用；DISABLED 为终态 |
| 围栏形状 | `RECT` / `POLYGON` | 矩形（4 点）/多边形（3–20 点） |
| 围栏规则 | `INTRUSION` / `CROSS` | 闯入/越界 |
| 视频流状态 | `ONLINE` / `OFFLINE` / `ERROR` | 在线/离线/异常 |
| 实时协议 | `RTSP` / `HLS`（Mock 可用 `HTTP`） | 实时播放协议；生产以 RTSP/HLS 为准 |
| 回放协议 | `HLS` / `MP4` | 回放协议 |
| 同步状态 | `SUBMITTED` / `UPLOADED` / `FAILED` | 已接收待上传/已上传服务器/上传失败；HTTP 处置响应和 WS `alarm_update` 共用 |
| 清点类型 | `PERSON` / `TOOL` | 人员/工器具 |
| 清点阶段 | `BEFORE` / `AFTER` | 工前/工后 |
| 清点来源 | `PAD` / `EDGE` | Pad 发起/边缘设备发起 |
| 作业阶段状态机 | `PRE_WORK` / `MONITORING` / `POST_WORK` / `CHECKOUT` / `CHECKED_OUT` | 工前清点/作业监护（唯一开启视频分析）/工后清点/销点核对/已销点终态 |
| 会话同步来源 | `PAD` / `EDGE` | Pad 发起/边缘设备发起 |
| 升级不可用原因 | `NO_UPDATE` / `CLOUD_UNREACHABLE` / `CACHE_EMPTY` / `APK_UNAVAILABLE` | 无更新/云端不可达/缓存为空/APK 不可用 |

---

## 14. 变更记录

| 日期 | 变更 |
|---|---|
| 2026-11-02 | 初版：WS 只保留报警；围栏/视频/设备/升级走 HTTP；HTTP Base 为 `/api/`；WS 无 `v`/`requestId`；增加字段字典。 |
| 2026-11-04 | 删除 WS `hello`/`hello_ack`：建链后直接 `sync_request`；不做版本/鉴权/能力握手，移除 `protocolVersion` 与 `capabilities.alarm`。 |
| 2026-11-04 | 报警证据扁平化：`alarm` 顶层直接下发 `evidenceSnapshotUrl`（单张）与可选 `clipUrl`，删除 `evidence.snapshotUrls` 包裹。 |
| 2026-11-04 | 报警视频延迟更新：视频录制完成后，边缘设备通过 `alarm_update` 顶层补发 `clipUrl`（可选 `evidenceSnapshotUrl`）；Pad 只合并非空证据字段，详情页自动出现播放按钮。 |
| 2026-12-17 | WS 扩展为打开 App 即建链（销点不断链），新增 `session_sync`/`session_state`/`session_login`/`workflow_stage` 支持 Pad↔边缘双向自动登录与五态状态机同步（仅 `MONITORING` 开启视频分析），HTTP checkout 成功后广播 `CHECKED_OUT`。 |
