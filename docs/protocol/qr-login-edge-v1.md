# 扫码登录二维码契约（边缘设备开发说明）

- 协议版本：v1（文档版本，不写入二维码）
- 日期：2026-11-04
- 适用：施工安全 Pad（`com.dl.iwatcher`）与现场边缘设备的扫码登录
- 关联协议：`qr-v1.md`（Pad 侧文档；字段与规则以此文和 `qr-v1.md` 为准）
- 联调二维码：`tools/mock-aibox/samples/qr/qr-login.png`（Pad 侧 Mock 仓库提供）

---

## 1. 适用范围

二维码由施工计划/检修平台签发；Pad 和边缘设备都通过摄像头扫描同一个二维码完成登录。两端各自校验、各自保存会话：

- Pad：登录后显示当班态势、施工计划、报警、清点等页面。
- 边缘设备：登录后把二维码中的 `plan.taskId` 作为当前施工计划，用于报警、围栏、清点、视频流等数据的作用域。
- 二维码只用于“人员 + 施工计划”的登录，不是设备鉴权 Token；**二维码不包含边缘设备 IP、端口或鉴权 Token**。
- 同一个二维码可以被 Pad 和边缘设备同时扫描；两端推导出的施工计划时间必须一致。

> `taskId` 是两端数据关联的唯一键。二维码里的 `taskId` 必须等于边缘设备当前施工计划 ID；不一致时边缘设备必须拒绝登录，否则报警同步、围栏、清点都会落到错误计划。

---

## 2. 二维码生成规则

- 编码内容：**UTF-8 的原始 JSON 字符串**，不要 Base64、不要加密、不要压缩、不要加 URL 前缀。
- 不要写 BOM；JSON 必须有且只有一个顶层对象。
- 字段名大小写敏感；字符串值区分中英文标点。
- 二维码建议使用 **M 级纠错**、四周留 4 个模块的静区。当前联调码约 533 字节，生成 1000×1000 PNG 可正常扫描。
- 二维码内容不能在生成端做换行美化后破坏 JSON；带换行/缩进的 JSON 可以扫描，接收端解析前应去除首尾空白。
- 签发方只发**一个计划日期**；如 `days` 发多个值，当前规则只取第一个非空值，多日语义需另行确认。
- 示例文件：
  - `tools/mock-aibox/samples/qr/qr-login.json`
  - `tools/mock-aibox/samples/qr/qr-login.png`

---

## 3. JSON 结构

### 3.1 完整示例（生产/带签名）

```json
{
  "issuedAt": "2026-11-04T20:00:00+08:00",
  "expiresAt": "2026-11-05T04:00:00+08:00",
  "person": {
    "id": "16016",
    "name": "张三",
    "role": "SITE_LEAD"
  },
  "plan": {
    "taskId": "202601211641114927023",
    "lineName": "5号线",
    "stationName": "宋家庄",
    "workType": "轨行区综合检修",
    "year": 2026,
    "month": 11,
    "days": ["04"],
    "tendays": 1,
    "starttime": "",
    "startmorrow": false,
    "constrainttime": "4",
    "endtime": "03:30",
    "endmorrow": true,
    "totalPersonCount": 15
  },
  "signatureAlg": "ECDSA_P256_SHA256",
  "signature": "Base64(DER签名，生产环境必填)"
}
```

### 3.2 联调示例（无签名，仅 debug 构建接受）

当前联调码 `qr-login.json` 实际内容：

```json
{
  "issuedAt": "2026-11-04T20:00:00+08:00",
  "expiresAt": "2027-12-31T23:59:59+08:00",
  "person": {
    "id": "16016",
    "name": "张三",
    "role": "SITE_LEAD"
  },
  "plan": {
    "taskId": "202601211641114927023",
    "lineName": "5号线",
    "stationName": "宋家庄",
    "workType": "轨行区综合检修",
    "year": 2026,
    "month": 11,
    "days": ["04"],
    "tendays": 1,
    "starttime": "",
    "startmorrow": false,
    "constrainttime": "4",
    "endtime": "03:30",
    "endmorrow": true,
    "totalPersonCount": 15
  }
}
```

> 该联调码没有 `signatureAlg`、`signature`。**只有 debug 构建可以接受它；生产构建必须拒绝。**

---

## 4. 字段说明

### 4.1 顶层字段

| 字段 | JSON 类型 | 必填 | 说明 |
|---|---|---|---|
| `issuedAt` | string | 生产必填 | 二维码签发时间，ISO-8601 带时区，例 `2026-11-04T20:00:00+08:00` |
| `expiresAt` | string | 生产必填 | 二维码过期时间，ISO-8601 带时区；过期拒绝登录 |
| `person` | object | 是 | 当前登录人员，见 §4.2 |
| `plan` | object | 是 | 当前施工计划，见 §4.3 |
| `signatureAlg` | string | 生产必填 | 固定 `ECDSA_P256_SHA256` |
| `signature` | string | 生产必填 | `Base64(DER)` 编码的 ECDSA 签名 |

### 4.2 `person`

| 字段 | JSON 类型 | 必填 | 说明 |
|---|---|---|---|
| `id` | string | 是 | 人员工号/人员 ID，稳定标识 |
| `name` | string | 是 | 姓名 |
| `role` | string | 否 | 角色；当前 Pad 主要使用 `SITE_LEAD`（施工负责人） |

> `person` 只包含 `id`、`name`、`role`；**不包含** `unit`、`trade`、`phone`，任何情况下都不要下发这三个字段。

### 4.3 `plan`

| 字段 | JSON 类型 | 必填 | 说明 |
|---|---|---|---|
| `taskId` | string | 是 | 施工计划 ID；**必须与边缘设备当前计划一致** |
| `lineName` | string | 否 | 线路名称，例 `5号线` |
| `stationName` | string | 否 | 车站名称，例 `宋家庄` |
| `workType` | string | 否 | 作业内容，例 `轨行区综合检修` |
| `year` | int | 是 | 计划年份，4 位 |
| `month` | int | 是 | 计划月份，`1`–`12` |
| `days` | array<string> | 是 | 计划日期数组，例 `["04"]`；取第一个非空值，允许 `"04"` 这种带前导零写法 |
| `tendays` | int | 否 | 旬：`1` 上旬、`2` 中旬、`3` 下旬；仅作业务元数据，不参与时间计算 |
| `starttime` | string | 否 | 开始时间 `HH:mm`；为空时按 `constrainttime` 推导 |
| `startmorrow` | boolean | 否 | 开始时间是否顺延到次日，默认 `false` |
| `constrainttime` | string | 否 | 开始时间约束；`"4"` = 运营结束后，默认开始时间取 `23:00` |
| `endtime` | string | 是 | 结束时间 `HH:mm`，例 `03:30` |
| `endmorrow` | boolean | 否 | 结束时间是否顺延到次日，默认 `false` |
| `totalPersonCount` | int | 是 | 计划总人数，必须大于 `0`；只有数字，没有人名册 |

**没有人员名册**：二维码不包含 `roster` 或人员名单；边缘设备只保存 `totalPersonCount` 和登录人员信息，不做姓名推断。

---

## 5. 施工计划时间推导

时区统一为 `Asia/Shanghai`。`issuedAt`/`expiresAt` 是**二维码本身的签发/过期时间**，与施工计划窗口是两套时间，不要混用。

### 5.1 规则

1. 基准日期 = `year` 年 `month` 月 `days` 第一个非空值。
2. 开始时间：
   - `starttime` 非空：取 `HH:mm`；
   - `starttime` 为空且 `constrainttime == "4"`：取 `23:00`（运营结束后）；
   - 两者都无法得到时间：二维码无效。
   - `startmorrow == true`：开始日期 +1 天。
3. 结束时间：
   - `endtime` 必填，取 `HH:mm`；
   - `endmorrow == true`：结束日期 +1 天；
   - 若结束时间不晚于开始时间且 `endmorrow == false`：结束日期自动 +1 天（跨零点保护）。
4. 计算结果必须满足 `end > start`；否则二维码无效。

### 5.2 示例

以上述联调码为例：

- 基准日期：`2026-11-04`
- `starttime=""`、`constrainttime="4"` → 开始 `23:00`
- `startmorrow=false` → 不跨天
- `endtime="03:30"`、`endmorrow=true` → 结束日期 +1 天
- 最终窗口：`2026-11-04T23:00:00+08:00` ～ `2026-11-05T03:30:00+08:00`

### 5.3 多日期

当前只支持一个日期。`days` 有多个值时，Pad 只取第一个非空值；边缘设备应保持同样行为，或由签发方改为一个二维码只发一天。不要自行把多个日期拼成一个长窗口。

---

## 6. 校验顺序

边缘设备、Pad 必须按相同顺序校验：

1. JSON 解析成功；去除首尾空白后必须是对象。
2. 必填字段存在且类型正确：
   - `person.id`、`person.name` 非空；
   - `plan.taskId` 非空；
   - `plan.totalPersonCount > 0`。
3. 计划时间可推导：`year/month/days/endtime` 合法，且能计算出 `start < end`。
4. **生产模式**：`issuedAt <= 当前时间 + 5 分钟`（允许签发端时钟偏差），且 `当前时间 <= expiresAt`。
5. **生产模式**：`signatureAlg == "ECDSA_P256_SHA256"`，并按 §7 验签。
6. **边缘设备额外校验**：`plan.taskId` 必须存在且等于本机当前施工计划；不一致拒绝登录。
7. 全部通过后才保存会话；失败不得部分覆盖当前会话。

### 联调模式（仅 debug）

- Pad 的 debug 构建会跳过第 4、5 步，方便扫描无签名联调码。
- 边缘设备的联调构建可以选择跳过第 4、5 步，但必须由明确的 debug/联调开关控制；**生产版本禁止跳过**。
- 第 1–3 步和第 6 步在生产、联调都必须执行。

---

## 7. 签名规则（生产）

- 算法：**ECDSA P-256（secp256r1）+ SHA-256**。
- 签名格式：`Base64(DER)`；如果签发方使用 `r||s` 原始 64 字节，需要另行约定，接收端不能猜。
- 公钥：内置在接收端或随安装配置下发，**不能放在二维码里**。
- 签名覆盖：固定字段顺序的规范化字符串，**不是原始 JSON**；`signature` 自身不参与签名。

### 7.1 规范化字符串

UTF-8；`\n` 分隔；空值/`null` 用空字符串；布尔用 `true`/`false`；数字用十进制整数；`days` 用逗号连接；**末尾没有额外换行**。

字段顺序固定为：

```text
issuedAt
expiresAt
person.id
person.name
person.role
plan.taskId
plan.lineName
plan.stationName
plan.workType
plan.year
plan.month
plan.days
plan.tendays
plan.starttime
plan.startmorrow
plan.constrainttime
plan.endtime
plan.endmorrow
plan.totalPersonCount
```

例如 `days=["04"]` 时该行是 `04`；`startmorrow=false` 时该行是 `false`；`totalPersonCount=15` 时该行是 `15`。

### 7.2 验签失败处理

- 任何字段缺失、Base64 解码失败、DER 解码失败、公钥异常、签名不匹配，全部按“二维码签名无效”拒绝登录。
- 生产环境不得提供“忽略签名”的开关。
- 修改上述规范化顺序属于协议变更，必须同步两端并升级协议文档版本。

---

## 8. 登录后的会话

边缘设备登录成功后保存：

- 人员：`person.id`、`person.name`、`person.role`
- 计划：`plan.taskId`、`lineName`、`stationName`、`workType`
- 计划时间：由 §5 推导出的开始/结束时间
- 计划总人数：`totalPersonCount`
- 二维码签发/过期时间：`issuedAt`、`expiresAt`

规则：

- 只有全部校验通过才替换当前会话；失败时保留旧会话并提示用户。
- 扫码登录新计划时，先停止/切换旧计划的报警、围栏、清点、视频流作用域，不能把新报警写入旧 `taskId`。
- 退出登录/会话过期时清除当前人员与计划作用域；二维码缓存不要长期保存完整内容。
- 二维码不提供边缘设备鉴权；设备 Token/密钥仍走独立的设备鉴权机制。

---

## 9. 建议的失败提示

| 情况 | 提示 |
|---|---|
| JSON 解析失败 | 二维码内容无法识别 |
| 人员字段缺失 | 二维码缺少人员信息 |
| `plan.taskId` 缺失 | 二维码缺少施工计划 |
| `totalPersonCount <= 0` | 二维码计划人数无效 |
| 时间字段无法推导 | 二维码施工计划时间无效 |
| `issuedAt` 在未来超过 5 分钟 | 二维码时间异常，请检查签发设备 |
| 已过期 | 二维码已过期，请重新申请 |
| 验签失败 | 二维码签名无效，请联系签发方 |
| `taskId` 与边缘当前计划不一致 | 二维码施工计划与当前设备任务不一致 |
| 相机权限拒绝/相机占用 | 需要相机权限 / 相机被其他应用占用 |

---

## 10. 自测清单

- [ ] 扫描联调码 `qr-login.png`，边缘设备能读出完整 JSON。
- [ ] 推导窗口为 `2026-11-04 23:00` ～ `2026-11-05 03:30`，与 Pad 一致。
- [ ] `starttime=""`、`constrainttime="4"` 时开始时间取 `23:00`。
- [ ] `endmorrow=true` 时结束日期为次日。
- [ ] 结束时间早于开始时间且 `endmorrow=false` 时能正确跨零点。
- [ ] `taskId` 与边缘当前计划不一致时拒绝登录。
- [ ] 缺少人员、缺少 `taskId`、计划人数 `<=0`、时间字段无效时全部拒绝。
- [ ] 生产模式：过期二维码拒绝；错误签名拒绝；无签名二维码拒绝。
- [ ] debug/联调模式：允许无签名二维码，但第 1–3 步和第 6 步仍执行。
- [ ] 扫描成功后报警、围栏、清点、视频流都使用新 `taskId`。
- [ ] 扫码失败不会覆盖当前已登录会话。
- [ ] 二维码内容不写入普通日志，不在界面展示手机号等敏感信息。

---

## 11. 联调文件

| 文件 | 说明 |
|---|---|
| `tools/mock-aibox/samples/qr/qr-login.json` | 联调码原始 JSON（无签名） |
| `tools/mock-aibox/samples/qr/qr-login.png` | 1000×1000 联调二维码图片 |
| `tools/mock-aibox/samples/qr/qr-no-roster.json` | 新版时间字段结构样例（旧样例计划） |
| `app/src/main/res/raw/qr_sample.json` | Pad debug“加载样例会话”使用的同一份联调数据 |
