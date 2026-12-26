# Nearo 多路径 — 调用方接入说明

状态：与 `cursor/nearo-multipath-report-5336` 上的代码一致
最后更新：2026-12-22
读者：第一次接入 `modules/multipath` 的调用方。本文假设你不了解模块内部实现，
只告诉你"要创建什么、要传什么、去哪里读结果"。设计细节见
`docs/multipath-control-plane.md`；本文只写接口，不写实现。

所有接口名都来自 `modules/multipath/` 下的公开头文件，逐一对过原文件。
接口速查表在第 10 节。

## 1. 一句话概述

你创建两个 `webrtc::multipath::MultipathSession`，一端一个。每个
`MultipathSession` 既是 `webrtc::Transport`（你的 `Call` 通过它发 RTP/RTCP），
也是收包入口（对端的 RTP/RTCP 经它重组后交给 `Call::Receiver()`）。

模块内部自己完成：路径握手、带宽探测、路径选择与淘汰、纠删码、码率分配、
画质与帧率决策。你要做的是：给它队列、给它候选路径、给它每条路径的传输
通道（`PathLink`），然后在正确的队列上驱动它。

一共有两个角色，对应一次会话的两端：

| 角色 | 谁是这一端 | 它做什么 |
|---|---|---|
| 被控端 `LeaseEndpointRole::kControlled` | 发媒体的一端 | 采集/编码走它的 `Call`，控制输入指令送达这一端 |
| 操控端 `LeaseEndpointRole::kController` | 收媒体、发控制输入的一端 | 解码显示走它的 `Call`，通过 `MultipathSession::SendControlInput` 把鼠标键盘事件发出去 |

两端代码结构相同，区别只在 `MultipathSessionConfig` 里填发送还是接收的
SSRC/payload type。两端都可以申请租约；只接收的一端不需要媒体配额。

## 2. 两端各自要创建什么

### 被控端（发媒体）

1. 一个 `MultipathSession`，`MultipathSessionConfig` 里填
   `send_media_ssrc`、`send_media_payload_type`、`send_rtx_payload_type`。
2. 一个自己的 `PathLink` 实现（见第 4 节），填进 `config.link`。
3. 一个 `Call`，其 `CallConfig::network_controller_factory` 必须填
   `session->network_controller_factory()`（见第 5 节，不要用默认的
   单路带宽估计器）。
4. `session->set_call(...)` 和 `session->set_receiver(call->Receiver())`。
5. `VideoSendStream`，`VideoSendStream::Config` 的 transport 填这个
   session。
6. （如果它是被控端）一个 `ControlInputReceiver` 实现，通过
   `session->SetControlInputReceiver(...)` 注册，用来收对端发来的控制输入。

### 操控端（收媒体、发控制输入）

1. 一个 `MultipathSession`，配置里填
   `receive_media_ssrc`、`receive_media_payload_type`。
2. 同样一个 `PathLink`、一个 `Call`（同样用
   `network_controller_factory()`）、`set_call` / `set_receiver`。
3. `VideoReceiveStreamInterface`，它的 RTCP transport 要把 RTCP 包送进本端
   session 的 `SendRtcp`。注意：直接在 RTCP 回调里再进 session 可能在同一
   个队列上重入；测试工具里用了一个先投递再发送的 `DeferredRtcpTransport`
   （`modules/multipath/testing/multipath_e2e_harness.cc`），照它做。
4. 定期把自己解码器的已渲染帧数喂给
   `session->OnRenderedFrames(cumulative_rendered, now)`（见第 5.3 节）。
5. 需要发控制输入时调用 `session->SendControlInput(body)`。

### 两端都要做

- 用**相同**的 `path_id` 调 `AddCandidatePath(path_id, is_direct)`：两端
  的候选列表必须对得上，否则握手找不到对端。
- 两端的 `MultipathSessionConfig::session_id` 取不同的值：它用来在同一个
  链路上区分"这帧是谁发的"。
- 会话开始时各调一次 `session->Start()`；结束时各调一次 `session->Stop()`。

## 3. 调用方必须提供的参数

### 3.1 会话队列

`MultipathSessionConfig::queue`（`TaskQueueBase*`）。session 的每个方法
都必须在这个队列上调用（少数注明"safe to call from any thread"的除外，
如 `GetStats`、`EncoderTargetKbps`、`OnRenderedFrames`）。

同一结构体里还要给：

- `MultipathSessionConfig::clock`（`Clock*`），
- `MultipathSessionConfig::field_trials`（`const FieldTrialsView*`），
- `MultipathSessionConfig::rtp_extensions`（`const RtpHeaderExtensionMap*`）：
  本端 `Call` 解析收到的 RTP 用的扩展映射，照
  `modules/multipath/testing/multipath_e2e_harness.cc` 那样与媒体流的
  扩展保持一致，
- `MultipathSessionConfig::name`（日志用）。

### 3.2 候选路径

`session->AddCandidatePath(const std::string& path_id, bool is_direct)`。
`is_direct` 为 true 的是直连路径（P2P），false 是中继路径。数量没有硬性
限制，模块的设计规模是 `kCandidatePathCount`（20）条候选、保持
`kSelectedPathCount`（10）条活跃，选择与淘汰由模块自己做，调用方不选。

### 3.3 每条路径对应的 `PathLink`

`MultipathSessionConfig::link` 是一个 `PathLink*`。`PathLink` 是模块定义的
抽象类，只有一个方法：

```cpp
virtual bool SendDatagram(const std::string& path_id,
                          std::span<const uint8_t> datagram) = 0;
```

也就是说你提供一个**按 `path_id` 分发**的对象，而不是每条路径一个对象：
模块把 `path_id`（就是你在 `AddCandidatePath` 里给的那个字符串）作为键。
一个真实实现里通常每条路径对应一个 socket 或一条 relay transport，
`SendDatagram` 按 id 查表转发，路径不可用返回 false。

反方向：数据到达时，你的传输层调用
`session->OnDatagram(path_id, datagram)` 把数据报交给 session，同样要在
会话队列上。

租约带来的路径没有现成的 `PathLink` 表项，走另一个口子，见 3.5。

### 3.4 是否启用租约

租约是**可选**的。不启用时什么都不用做：session 的行为与没有控制面时完全
相同，这是已验收的回归行为。

启用时的组成：

```cpp
// modules/multipath/lease_client.h
LeaseClientConfig client_config;          // client_session_uuid、role、
                                          // want_paths、region、各种间隔
PathPool pool(PathPool::Config{.bind = 你的回调}, session.get());
LeaseClient client(client_config, &server /*你的 LeaseServer*/, &pool);
```

- `PathPool` 实现 `LeaseHandler`，把租约应用到 session 上（session 自己
  实现 `PathPool::Sink`，直接把 `session.get()` 当 Sink 传进去即可）。
- `PathPool::Config::bind` 是 `PathPool::EndpointBinder`：
  `std::function<bool(const LeasedPath&)>`。租约里的 `LeasedPath::endpoint`
  对模块是 opaque 字符串，**由你**把它变成可用的传输（比如建 socket 或
  注册到 relay 客户端）；返回 false 时这条路径被跳过，租约的其余部分照常
  应用。
- `LeaseClientConfig::role` 填 `LeaseEndpointRole::kControlled` 或
  `LeaseEndpointRole::kController`，按你是哪一端。
- 两端都可以启用；只接收的一端不需要媒体配额。
- 驱动：`client.Start(now)` 申请第一份租约，之后周期性调用
  `client.Tick(now)`（一秒几次就够）和 `pool.Tick(now)`（租约宽限到期要靠
  它退休路径）。**在会话队列上驱动**，这样 `PathPool` 才能就地改 session。
- 结束时 `client.Stop(now)`：发出释放请求即返回，不阻塞媒体队列。

### 3.5 `LeaseServer` 实现

`LeaseServer`（`modules/multipath/lease_server.h`）是模块到调度服务端的
传输缝，四个纯虚方法：

| 方法 | 对应服务端调用 |
|---|---|
| `RequestLease(const LeaseRequest&)` | 拉一批候选路径和配额 |
| `RenewLease(const std::string& lease_id)` | 续租，可返回调整后的配额与路径 |
| `ReportUsage(const UsageReport&)` | 上报一个窗口的用量 |
| `ReleaseLease(const std::string& lease_id)` | 结束时释放，发完即返回 |

返回值是 `LeaseCallResult`，其 `Code` 枚举与 HTTP 结果一一对应（`kOk`、
`kUnavailable`、`kNotFound`、`kServerError`、`kTimeout`、`kMalformed`），
你的绑定直接映射即可。

**模块不提供真实服务端。** 模块里没有 socket、没有 HTTP 客户端；JSON
编码和 HTTPS/gRPC 绑定属于你的 `LeaseServer` 实现，写在模块外。模块里唯一
的现成实现是测试用的
`webrtc::multipath::testing::FakeLeaseServer`
（`modules/multipath/testing/fake_lease_server.h`），它没有网络，只用于
单元测试。不要把"接了 `LeaseServer` 接口"理解成"已经有一个可部署的
调度服务端"。

## 4. 带宽由谁探测，结果从哪个统计接口读出

**模块探测。** `MultipathSession` 内部的 `PathController` 在每条路径上做
三类探测，调用方不做任何带宽测量：

| 探测 | 何时 | 配置项（`PathControllerConfig`） |
|---|---|---|
| 连接探测 | 路径刚握手完成 | `connect_probe_steps` |
| 成长探测 | 有空闲带宽迹象时再探一档 | `probe_growth_percent`、`probe_duration_ms` |
| 组探测 | 多条路径疑似共享瓶颈时整组一起探 | `group_probe_step_percent` |

共享瓶颈的组 cap 有一个来源值得知道：多条路径第一次同时拥塞时，cap
先保守地取成员整形速率之和（"安静合并"）。这份 cap 从未经过链路检验，
所以紧随其后的过驱 sighting 会用 300 ms 窗口对齐比较"推出去的"和
"到达的"（`group_overdrive_ratio`，默认 1.5 倍）——推送远超送达说明
各路自己的估计加起来根本不是这条链路的容量，cap 直接按 1.1×送达写
（计数 `EstimateCounters::cap_writes_overdrive`）。没有它，一个把十条
各自诚实的路径估计加总到一条 9 Mbps 上游上的启动会把阶梯送进链路
扛不住的档，直到真正的丢包来纠正。

**结果从 `MultipathSession::GetStats()` 读。** 它返回 `SessionStats`（可从
任意线程调用），带宽相关字段：

| 字段 | 含义 |
|---|---|
| `SessionStats::paths[i].bandwidth_kbps` | 该路径的容量估计（`PathSnapshot`） |
| `SessionStats::paths[i].rate_kbps` | 该路径当前被整形的发送速率 |
| `SessionStats::aggregate_rate_kbps` | 整个路径集合能承载的带宽（已扣除共享瓶颈的重复计算） |
| `SessionStats::media_rate_cap_kbps` | 媒体+纠错+重传的在途上限 |
| `SessionStats::encoder_target_kbps` | 编码器目标码率 |
| `SessionStats::quality.usable_bandwidth_kbps` | 画质决策用的可用带宽 |

同一份 `SessionStats` 里还有每路径的 `PathSnapshot`（`rtt_ms`、
`loss_ratio`、`phase`（`PathPhase`）、`active`、`quota_kbps`、`retired`）
和 `PathWireStats`（`tx_bytes`、`rx_bytes`、`lost_packets`）。

对 `Call` 的方向：session 自身实现了 `MultipathRateSource`
（`EncoderTargetKbps()`、`AggregateRateKbps()`、`LossRatio()`、
`RoundTripTime()`），`MultipathNetworkController` 用它替换 `Call` 默认的
单路带宽估计器。这就是第 2 节里"`CallConfig::network_controller_factory`
必须填 `session->network_controller_factory()`"的原因——你不需要、也不应该
再给 `Call` 配别的估计器。

## 5. 画质、帧率、纠错由模块内部决定

调用方**不需要逐帧调参数**。三件事全部在模块内：

### 5.1 画质与帧率

`PathController` 内部持有 `QualityController`，按可用带宽在
720p → 1080p → 1440p → 4K 的阶梯上选择分辨率，并在预算不足时沿
60 → 50 → 40 → 30 → 25 → 20 fps 的阶梯降帧率（20 fps 是硬底），带迟滞。
**起始帧率高于 50 时，帧率先受保护**（`fps_hold_floor`，默认 50）：
显示帧率是产品目标，帧率降档只改采集节拍，分辨率降档却是编码器重启
（关键帧突发）——所以帧率还在地板之上、分辨率还有得让（高于 720p）时，
一次饥荒降的是分辨率档，帧率保持。`fps_protected_resolution_confirm_ms`
（默认 1750，加 250 ms 停留合计 2 s）是这条路的确认时间。到 720p 或帧率
已到地板，才按下面的规则降帧率。为保护帧率而放弃的分辨率档，
`fps_protection_reclaim_ms`（默认 10 s）内不回升。起始帧率 ≤50 的会话
地板等于起始帧率，这条保护不生效。三条规则约束换档：

- **升分辨率要按 `start_fps` 定价**：预算付不起下一档在起始帧率下的需求
  （`FpsNeedKbps(下一档, start_fps)`）就不升档。否则一次升档会让帧率阶梯
  往下走——采集帧率在没有带宽问题的网络条件下下降。4K 档另按
  `transmitted_peak_kbps`（默认 40 Mbps 的发送峰值）定价。
- **降帧率档带 250 ms 停留加 500 ms 确认**（`fps_down_dwell_ms` +
  `fps_down_confirm_ms`）：码率立即跟随预算，但降档是需求收缩，
  探针摆动造成的瞬时低预算不该触发它。同一场饥荒的第一档走完
  停留 + 确认（750 ms）之后饥荒被锁定（`famine_confirmed`），后续各档
  只等 250 ms；预算回到 margin 之上连续 250 ms 后锁定解除。当预算同时
  跌破分辨率档的 margin（真崩溃）时只等停留。
- **升帧率档要连续富余**：连续 3 个 500 ms 窗（`fps_up_window_ms` ×
  `fps_up_confirm_windows`，合计 1.5 s ≈ 300 ms RTT 下的两个组探测周期）
  里每一拍预算都 ≥ 下一档全需的 1.1 倍（`fps_up_margin`）才升一档；
  任何一拍不富余，计数清零重来。不对称是故意的：降档是安全，升档是赌注。
- **媒体就绪前帧率阶梯不动**：路径未就绪时 usable 读零，那不是测量。
  分辨率阶梯照常（启动时的 margin 判断不依赖带宽）。

媒体未就绪时帧率阶梯整体冻结（不计时、不记录）；

调用方唯一能给的开关都在 `PathControllerConfig::quality`
（`QualityControllerConfig`）里：

- `start_fps`：起始帧率，帧率阶梯只降不升超过它；
- `adapt_fps`：置 false 时帧率钉死在起始值；
- `fixed_resolution`：手动模式，钉死分辨率，只有码率跟随带宽。

**调用方要做的只有一件事：把模块的决定应用到自己的采集/编码管线。**
读 `GetStats().quality`（`QualityTarget`：`resolution`、`fps`、
`bitrate_kbps`、`usable_bandwidth_kbps`），当 `resolution` 或 `fps` 变化时
调整采集分辨率与编码器配置；码率本身不用你管，`MultipathRateSource` 已经
把它送进 `Call`。分辨率/高度换算用模块提供的 `ResolutionWidth` /
`ResolutionHeight` / `ResolutionName`（`quality_policy.h`）。
帧率档的每次变化都记录在 `SessionStats::fps_changes` 里
（时间、from→to、当时的可用带宽、滤波预算、被放弃/采取档的需求
`need_kbps`、该拍定价的 `overhead_kbps`、原因 `reason`：kFamine / 
kCollapse / kSurplus）；分辨率档的每次变化记录在 `SessionStats::
quality_changes`（含 `budget_kbps` 与 `reason`：kBudgetUp / kBudgetDown /
kHealth / kFpsProtection）：降档在线上不可见，报告里必须能查到它为什么降。

健康降档会置一个 hold（`health_hold()`），它在位时分辨率阶梯不得爬升，
直到接收端证据连续 `health_recovery_dwell_ms`（默认 8 s）达标。有一个
提前解除：恢复达标、且**过滤预算已经低于本次生病放弃的最高档的需求**
（`FpsNeedKbps(被放弃档, start_fps)`）连续 `health_hold_release_ms`
（默认 500 ms）时，hold 提前解除——预算付不起死掉的那一档时，带宽阶梯
本身就是闸门，升档本来就回不去；预算仍然付得起时 8 s 照旧，那正是 hold
存在的场景。任一拍不满足（生病、证据未知、预算回到需求之上）计数清零。

### 5.2 纠错（FEC）

跨路径纠删码由模块内部决定：`PathController` 按测得的丢包给
`erasure_loss_floor` / `erasure_loss_margin` / `erasure_loss_cap` 定参，
`PathScheduler` 按 `erasure_failure_target`、`parity_share_of_media` 等
（`PathScheduler::Config`）生成校验包并跨活跃路径分发。调用方不配 FEC
强度，也不会收到每帧的纠错回调。

### 5.3 接收健康反馈（调用方要喂的一个数）

模块的带宽阶梯看不见"帧到了但没显示"这种失败，所以接收端要把最终的
显示结果喂回来：接收端定期调
`session->OnRenderedFrames(cumulative_rendered, now)`
（`cumulative_rendered` 是解码器累计已渲染帧数）。session 把它与自身
释放出去的帧数对比，经 `kHealth` 消息发给对端，画质策略据此强制降档或
解锁升档。这是接收端调用方**唯一**必须提供的媒体侧输入。

接收端还有一个模块自己兜底、调用方可选加强的环节：**死洞看门狗**。
一帧带着洞被释放（校验和 RTX 都没补上）后，RTX 路径有
`2×最小活动 RTT + 200 ms` 的窗口把它补齐；超时的洞意味着这个包没了，
洞之后的所有帧在下一个关键帧之前都无法解码——标准 WebRTC 的
"3 s 无可解码帧"超时会让接收端一次丢掉积压的整段画面（实测一次停顿
3.2 s、帧缓冲一次丢 90 帧）。看门狗按 `dead_gap_timeout_ms`
（`ReassemblerConfig`，session 每 control pass 按
`2×MinActiveRttMs + 200` 跟随）检测这种洞，限频（一个窗口最多一次）地调
`MultipathSessionConfig::request_key_frame`。接收端调用方应把它接到
`VideoReceiveStreamInterface::GenerateKeyFrame()`（在 session 的队列上
调，即接收流的包序；产生的 PLI 经 transport 发出，deferred 发送即可，
不要在回调里同步发包）。不接也能跑——只是纠不回来的洞退化为标准超时。

## 6. 浏览器操控端的兼容约束

**这是一个接入约束，不是已完成的浏览器产品。**

多路径的握手、接收报告、纠删校验、健康反馈都走模块私有的帧格式，标准
浏览器只实现标准 WebRTC，**不能理解这些私有帧**。因此：

- 不要期望浏览器直接充当操控端与被控端跑多路径。
- 兼容方式是**运行时协商**：建立连接前先探明对端是否支持多路径；不支持
  时退回单路标准 WebRTC。
- 这套协商逻辑**模块里没有**，也不在本仓库的计划内：模块不提供信令，
  能力协商由你的信令层完成。目前也没有可部署的浏览器端实现。

落地含义：把多路径做进一个"浏览器操控 + 本端被控"的产品时，你的信令
层必须能对每个会话回答"对端支不支持"，并把不支持的会话切回标准单路
`RTCPeerConnection`。协商失败要退回，而不是静默失败。

## 7. 租约服务器不可达时的行为

降级规则一句话：**服务端不可达时，继续用你自己已经给出去的候选列表，
不加任何配额，媒体不中断。** 这与"没有控制面"的会话行为完全一致。

具体行为（与 T1 已交付并验收的实现一致）：

| 情况 | 模块行为 |
|---|---|
| `RequestLease`/`RenewLease` 返回 `kUnavailable` 或 `kTimeout` | `LeaseClient` 不动 session，按指数退避+抖动重试，间隔从 `LeaseClientConfig::request_retry_base_ms`（500 ms）涨到 `request_retry_max_ms`（30 s）；媒体照常走你的候选列表 |
| 服务端返回的租约内容非法（`ValidateLeaseResponse` 非 `kValid`：空路径列表、重复 `path_id`、配额为 0 等，见 `LeaseValidity`） | 整份租约被拒绝，保持你的候选列表，不加配额 |
| 租约里的 `path_id` 与你已有的候选冲突 | 整份租约被拒绝（`PathLink` 按 id 键控，冲突会串路） |
| `ReportUsage` 返回 `kNotFound` | 视为服务端丢了租约：重新申请，不向失效租约重试 |
| `ReportUsage` 返回 `kServerError` | 样本进入有上限的缓存（`usage_cache_limit`，默认 6 个窗口，满则丢最旧），下个周期重试 |
| 租约 TTL 到期且续租失败 | 先宽限（宽限期 = 租约剩余 TTL），路径继续可用；宽限结束由 `PathPool::Tick` 调 `RetirePath`：配额置 0、标 `retired`、不再握手、不再被选择，但**路径本身保留**（租约不是对路径的否定判断，不会删除路径）。服务端恢复后同一 `path_id` 会随新租约经 `ReviveLeasedCandidate` 复活 |
| 正常 `Stop()` | `LeaseClient::Stop` 发出 `ReleaseLease` 即返回，不阻塞媒体队列 |
| 配额生效时 | 配额是硬上限：钳在可用带宽上（编码目标、调度速率同源），不做主动丢包；配额受限路径不再做成长/组探测，但连接探测不受配额限制 |

要点：**调用方必须始终提供一份能在没有服务端时独立工作的候选列表。**
租约是"更好"（不争抢、有全局视角），不是"必需"。

## 8. 最小调用顺序

被控端 + 操控端通用的最小序列（省略了 VideoSendStream/VideoReceiveStream
的编解码配置细节，那些与单路 WebRTC 相同）：

```cpp
// ---- 两端各自执行，代码相同，配置不同 ----
// 1. 配置并创建 session（此时 Call 还不存在，call/receiver 留空）
MultipathSessionConfig config;
config.session_id = 本端唯一的 id;          // 两端不同
config.clock   = &clock;
config.queue   = &queue;                    // 之后所有调用都在这个队列上
config.field_trials = &field_trials;
config.link    = &my_path_link;             // 你的按 path_id 分发的传输
config.send_media_ssrc = 1;                 // 被控端填发送三元组
config.send_media_payload_type = 100;       // （操控端改为填
config.send_rtx_payload_type = 101;         //   receive_media_ssrc /
                                            //   receive_media_payload_type）
auto session = std::make_unique<MultipathSession>(config);

// 2. 候选路径：两端用相同的 path_id 集合
for (const auto& c : my_candidates)
  session->AddCandidatePath(c.id, c.is_direct);

// 3. （可选）接控制面：见第 3.4 节；随后由你的循环驱动
//    client.Start(now); ... client.Tick(now); pool.Tick(now);

// 4. 用 session 的网络控制器工厂建 Call（不要用默认估计器）
CallConfig call_config;
call_config.network_controller_factory = session->network_controller_factory();
Call* call = Call::Create(std::move(call_config));
session->set_call(call);
session->set_receiver(call->Receiver());

// 5. 挂媒体流：send stream 的 transport 填 session（被控端）；
//    receive stream 的 RTCP transport 转发进 session（操控端）。
//    （被控端在此注册 ControlInputReceiver。）

// 6. 全部就绪后启动
session->Start();          // 所有候选路径开始握手，随后自动探测、选择

// 7. 运行期间
//    - 操控端：session->SendControlInput(...); 并定期
//      session->OnRenderedFrames(rendered, now);
//    - 需要观测时：SessionStats stats = session->GetStats();
//    - 采集/编码分辨率跟随 stats.quality（第 5.1 节）

// 8. 结束（顺序与创建相反；都在会话队列上）
client.Stop(now);          // 若启用了租约：发出释放即返回
send_stream->Stop(); recv_stream->Stop();   // 你的流
call->DestroyVideoSendStream(...); call->DestroyVideoReceiveStream(...);
//    先放掉还在队列里、目标指向 session 的 RTCP，再停 session
session->Stop();           // 停掉全部周期工作，之后不再收包
```

## 9. 容易踩的坑

- **一切调用上会话队列。** 除了标明"safe to call from any thread"的
  `GetStats`、`OnRenderedFrames`、`MultipathRateSource` 四个读数，其余
  方法（含 `OnDatagram`、`AddCandidatePath`、`Start`、`Stop`、租约
  `Tick`）都必须在 `config.queue` 上。
- **候选列表两端一致。** `path_id` 是两端共享的键，`PathLink` 靠它分发。
- **直连路径要先给机会。** `PathControllerConfig::direct_connect_timeout_ms`
  （默认 450 ms）内直连不通，模块自动转用中继集合，你不需要干预。
- **不要自己再乘 0.8 或做二次折扣。** 配额/可用带宽已经是策略输入本身。
- **不要把 `FakeLeaseServer` 带进生产。** 它没有网络。
- **浏览器端走第 6 节的协商退回，不要硬连。**

## 10. 接口速查表

全部声明位置都在 `modules/multipath/`：

| 接口 | 头文件 |
|---|---|
| `MultipathSession`、`MultipathSessionConfig`、`SessionStats`、`PathWireStats`、`ControlInputStats`、`PathLink`、`ControlInputReceiver` | `path_session.h` |
| `PathController`、`PathControllerConfig`、`PathSnapshot`、`PathPhase`、`ProbeStep` | `path_controller.h` |
| `MultipathRateSource`、`MultipathNetworkController`、`MultipathNetworkControllerFactory` | `multipath_network_controller.h` |
| `QualityTarget`、`VideoResolution`、`QualityControllerConfig`、`QualityController`、`QualityChange`、`ChooseQuality`、`ChooseQualityForBandwidth`、`ResolutionWidth`、`ResolutionHeight`、`ResolutionName`、`ReceiveHealthInput` | `quality_policy.h` |
| `SchedulerStats`、`PathScheduler::Config` | `path_scheduler.h` |
| `ReceiveHealthStats`、`ReassemblerConfig` | `path_reassembler.h` |
| `PathMetrics`、`kCandidatePathCount`、`kSelectedPathCount`、`kMax4kPeakBitrateKbps` | `path_types.h` |
| `LeaseServer`、`LeaseCallResult` | `lease_server.h` |
| `LeaseClient`、`LeaseClientConfig`、`LeaseHandler` | `lease_client.h` |
| `PathPool`、`PathPool::Config`、`PathPool::EndpointBinder`、`PathPool::Sink` | `path_pool.h` |
| `LeaseRequest`、`LeaseResponse`、`LeasedPath`、`LeasePathKind`、`LeaseEndpointRole`、`LeaseValidity`、`ValidateLeaseResponse`、`UsageReport`、`UsagePathReport`、`UsageCounters`、`EvictionCause`、`EvictionCauseToString`、`EvictionCauseFromString` | `lease_types.h` |
| `UsageTracker` | `usage_tracker.h` |
| `FakeLeaseServer`（仅测试） | `testing/fake_lease_server.h` |

## 11. 链路变化时的行为（M8 轮）

**估计侧：先问再动。** 共享瓶颈组的 cap 由组探测的判决维护。探测的要价有界
（抬升后的 cap 与「约 2×当前推送 + 10 Mbps」取小），所以一次探测在健康链路上
是「carried」（cap 保留抬升），在缩水的链路上是「queued」——链路把要价拒绝了，
判决读探测窗口内链路的峰值送达（`PeakDeliveredKbps`，50 ms 滑窗、跳过报告间隔
污染的窗口），按共享瓶颈的余量系数（1.10，与 saturated sighting 同语义）写回
cap。`estimate_counters.cap_writes_refused_reask` / `group_probes_refused`
是它的证据链；verbose 日志里是 `refused-reask` 行。已收敛的钉点（写入重复原值）
回到 `demand_cap_recheck_ms`（500 ms）的复问节奏；纠正中的组按探测冷却轮转。
需求受限的组停在安全天花板（`kMaxGroupCapKbps`）上时继续按 500 ms 复问——
天花板是对要价的界，不是链路的证据。租约天花板照旧封嘴。

**会话侧：全集合静默得宽限。** 全部路径在同一窗口内失去反馈是网络闪断，不是
路径死亡：判死等待 `feedback_lost_grace_ms`（默认 1000 ms）在常规定时之上。
宽限期间路径保留相位、容量估计和组 cap，ping 以空闲间隔继续发；回声一回来，
下一个控制拍重新选中，不握手。超过宽限的断连走完整的驱逐 + 重握手路径。

**质量侧不变。** 阶梯、health hold、fps 保护都保持 r4 的行为。链路收缩的纠正
现在是探测判决直接写 cap（不丢包也纠正），预算环跟在后面降档；链路扩张时
carried 判决保留抬升、峰值送达按余量写入，升档时间在诚实 cap 下约为
1.0-1.4 s（1500 ms 门槛内）。
