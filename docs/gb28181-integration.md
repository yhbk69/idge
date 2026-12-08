# GB28181 平台联调文档（边缘设备侧）

- 适用：idge 作为 GB/T 28181-2016 **设备侧**接入国标平台（SIP 服务端）的联调与排障。
- 代码：`src/business/sip/`（信令 `gb28181_manager.cpp`、配置 `gb28181_config.cpp`、取流 `gb28181_media.cpp`、PS/RTP `gb28181_rtp.cpp`）；机制细节见 [src/business/sip/README.md](../src/business/sip/README.md)。
- 接入方式：改 `data/config.json` 的 `gb28181` 段 + 重启主程序。设置页没有国标配置界面。

## 1. 能力范围

已实现：REGISTER（401 摘要认证重发、到期前 15 秒续注）、Keepalive 心跳、DeviceInfo / Catalog / DeviceStatus 查询应答（MANSCDP）、INVITE 点播（SDP 协商、SSRC 对齐）、PS 封装 H.264 的 RTP 推流（UDP 与 TCP-RFC4571 两种收流方向按平台 offer）、BYE 停流后可复点、运行时通道绑定切换（ONVIF 选择后注销/激活）、"识别流"（推送已画检测框的本机画面）。

不在当前范围：被叫收流、目录订阅/Notify、报警事件上报（MESSAGE Alarm）、录像检索回放下载（RecordQuery/Playback）、SIP over TCP/TLS、媒体加密。

## 2. 联调参数

### 2.1 `platform` 段（一个平台一条）

| 键 | 默认 | 联调要点 |
|---|---|---|
| `serverHost` | 无（空则整段不启用） | 平台 SIP 服务器 IPv4 地址。只接受 IPv4 字面量，填域名时注册静默不发 |
| `serverPort` | `5060` | 平台 SIP 端口 |
| `serverCode` | 无 | 平台 20 位国标编码，须与平台侧登记一致 |
| `serverDomain` | 缺省取 `serverHost` | 平台域编码（前 10 位），参与 Via/To 头构造 |
| `password` | 无 | 注册鉴权口令，401 后按 Digest(MD5) 计算；可被 `streams[].password` 覆盖 |
| `localHost` | `0.0.0.0` | SIP UDP 绑定地址，IPv4 字面量或 `0.0.0.0` |
| `localSipPort` | `5060` | 本机 SIP 端口；整机仅这一个 SIP socket |
| `advertiseHost` | 取 `localHost` | 写进 Via/Contact 的对外地址。绑 `0.0.0.0` 时**必须显式填本机在平台可达网段的 IP**，填 `0.0.0.0` 会被拒绝 |
| `advertiseSipPort` | 取 `localSipPort` | NAT/多网卡场景与 localSipPort 分开填 |
| `registerExpires` | `3600` | 注册有效期（秒）。建议 ≥60；收到 0/负值会导致高频重注册（见 §5） |
| `heartbeatInterval` | `30` | Keepalive 间隔（秒），注册成功后开始计时；需小于平台的离线判定窗口 |
| `transport` | `udp` | 当前发包固定 UDP，此键仅作记录 |
| `userAgent` | `idge/GB28181` | 平台侧设备列表可见 |

### 2.2 `streams[]` 段（一路通道一条）

| 键 | 必填 | 说明 |
|---|---|---|
| `deviceCode` | 是 | 通道 20 位国标编码（平台按它点播），空则这条流被丢弃；编码规则与平台侧登记保持一致 |
| `source_id` | 是 | 引用 `video.sources[]` 里的取流条目；取流类型/地址/宽高帧率都登记在那张表。空或悬空则丢弃并打日志 |
| `deviceName` | 建议 | 目录/设备信息里回报给平台的名字；含中文时注意 §6 编码事项 |
| `bitrate` | 否 | 默认 2000000，仅重编码路径生效；源本身是 H.264 时直通透传，此值无效 |
| `ssrc` | 否 | 备用 SSRC；INVITE SDP 带合法 `y=` 时以平台值为准 |
| `enabled` | 否 | 默认 `true`；`false` 的条目仍建运行时，可被 ONVIF 绑定动态激活 |
| `channelCode` / `serverCode` / `password` | 否 | 缺省回退 platform 段 |

启动判据（`Gb28181Config::load`）：`serverHost` 非空，且至少一条流同时具备 `source_id`（引用命中注册表）与 `deviceCode`。凑不齐时整段静默不启动，主程序照常运行。

### 2.3 配置样例

```json
{
  "gb28181": {
    "platform": {
      "localHost": "0.0.0.0", "localSipPort": 5060,
      "advertiseHost": "192.168.1.60",
      "serverHost": "192.168.1.100", "serverPort": 5060,
      "serverCode": "34020000002000000001", "serverDomain": "3402000000",
      "password": "<平台分配>", "registerExpires": 3600, "heartbeatInterval": 30
    },
    "streams": [
      { "source_id": "net-cam-1", "deviceCode": "34020000001320000001", "deviceName": "1号作业面" },
      { "source_id": "net-cam-2", "deviceCode": "34020000001320000002", "deviceName": "2号作业面" }
    ]
  }
}
```

## 3. 时序

### 3.1 注册与保活

```
启动 → 绑 localSipPort → 每 200ms 事件循环
  ├─ 到注册时刻 → REGISTER（首轮裸发）
  │     401 → 取 nonce/realm 计算 Digest → 带 Authorization 重发
  │     200 → registered，排定 expires-15s 后续注
  └─ registered 且到心跳时刻 → MESSAGE Keepalive（Notify 体 <Status>OK</Status>）
```

### 3.2 点播（平台 INVITE 到出流）

```
平台 INVITE（SDP：c=/m=video/y=）
  → 100 Trying
  → y= 非法：488 拒掉
  → 200 OK（SDP：m=video 9 ... 96、a=sendonly、a=rtpmap:96 PS/90000、y=10位SSRC）
  → 起媒体线程：按 source_id 开流 → H.264 直通 或 硬解→缩放→h264_rkmpp 硬编（退档 libx264 zerolatency）
  → PS 复用 → RTP（PT=96，≤1400B/包）按 offer 的 UDP/TCP 发往平台
  首帧约束：等齐 SPS+PPS+IDR 才开始发包；开流前 5 秒按墙钟限速
平台 BYE → 停媒体、清会话；配置与运行时保留，可再次 INVITE
```

ACK 信令当前不做处理：200 OK 之后推流即开始，平台不发 ACK 也照常出流。

### 3.3 ONVIF 动态绑定

视频监控页 ONVIF 搜索选定通道后：对未选中通道发 `Expires:0` 注销并停流，对选中通道建立/刷新注册并更新取流地址（内存态覆盖，配置文件回写原值）。选择结果重启后恢复为按配置文件启动。

## 4. 启动与观测

```bash
# 配置就绪、重启后：
./run.sh 2>&1 | grep GB28181
#   GB28181 stream dropped: 第N条流…   ← 该条流被丢弃，原因在行内
#   GB28181 media opened / RTP PS sent / INVITE …  ← 点流出流证据
ss -lnup | grep 5060                   # SIP 端口已绑
```

平台侧依次确认：设备在线（注册成功）→ 目录能列出各 `deviceCode` → 点播某通道 → 画面出现（首帧最长等 5 秒属预期）。

## 5. 常见失败与排查

| 现象 | 判据与处置 |
|---|---|
| 平台看不到设备，且日志无任何 GB28181 行 | 多半整段没启动：`serverHost` 为空、或所有流被启动判据丢弃。逐条查 `grep dropped`——缺 `source_id`、引用在 `video.sources[]` 里不存在、缺 `deviceCode` 各有一条日志 |
| 设备始终不在线，日志有 REGISTER 无 200 | `serverCode`/`serverDomain`/`password` 与平台登记不符（401 循环）；或 `advertiseHost` 没填/填了平台回不去的地址。抓包看 REGISTER 的 To/Contact |
| 注册报文根本没发出 | `serverHost` 填了域名：地址解析失败时发送函数直接返回且不打日志。先换 IPv4 字面量 |
| 上线后周期性掉线（平台判定离线） | `heartbeatInterval` 大于平台离线窗口，或续注窗口内网络抖动。缩短心跳间隔并核对 `registerExpires` |
| 点播后黑屏 | 按序查：① 平台要求 TCP 被动（passive）收流——当前 answer 固定 `a=setup:active`，双方都主动连会连不上；② `source_id` 指向 camera 且同一路设备正被监控页占用（v4l2 互斥），改推 RTSP 源；③ 源打不开（地址/口令失效）；④ 平台 `y=` SSRC 非法——已回 488，属正常拒绝 |
| 有流但分辨率/码率与配置不符 | 源本身是 H.264 时走透传，注册表宽高帧率与 `bitrate` 均不参与；要限带宽就换非 H.264 源或让链路走重编码 |
| 平台侧设备名中文乱码 | MANSCDP 报文声明 GB2312、实发 UTF-8。纯 ASCII 名无影响；要中文名需在本模块补转码（见 sip README） |
| 平台查录像返回空 | 设备对未知 MESSAGE 一律先回 200、正文为空——表现为"录像清单为空"。属 §1 未实现范围，与平台确认口径 |
| 端口冲突起不来 | 同机另有国标实例或占用 5060/UDP。整机只有一个 SIP socket |
| 反复 INVITE 后想换取流地址 | 设置页改 `video.sources[]` 后下一次点播即生效，无需重启；点播进行中需先 BYE |

## 6. 限制与安全提醒

- 入站 SIP 请求当前不做来源鉴别：同网段任意主机可构造 BYE 停流或伪造 INVITE 改变 RTP 目的地址。联调网段只放可信主机（与 [docs/deployment.md](deployment.md) 的隔离前提一致）。
- 日志会打印含账号口令的 RTSP 取流地址，对外提供日志前需脱敏。
- `registerExpires` 填 0/负值会触发高频注销型 REGISTER，配置时保持 ≥60。
- `streams[]` 空 `deviceCode` 的条目在加载期即丢弃；`channelCode` 写空串会让报文认领判断失真，通道字段建议全部显式给值。
- 与检测链路共享摄像头设备：国标 `type=camera` 引用与视频通道引用同一物理设备时互斥，正式部署让国标走 RTSP 源。

## 7. 联调准备清单

1. 向平台索取：平台编码/域/IP/端口、为本设备分配的注册编码与口令、各通道 `deviceCode`。
2. 本机登记：`video.sources[]` 先建好各路的取流条目，`gb28181.streams[]` 逐条引用并填 `deviceCode`。
3. 网络：确认本机对平台侧 UDP 5060 双向可达、RTP 目的端口未被防火墙拦截；`advertiseHost` 填平台可回程的地址。
4. 演练顺序：注册上线 → DeviceInfo/Catalog → Keepalive 稳定 10 分钟 → 逐路 INVITE 出画 → BYE 复点 → 识别流切换（如需）。
5. 留证：每步抓 `grep GB28181` 日志与平台侧截图，作为验收材料（对应 [docs/requirements.md](requirements.md) FR-GB 系列）。
