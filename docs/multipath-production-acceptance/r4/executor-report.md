# 第四轮生产化报告（升档延迟 + 显示/编码比）

分支 `cursor/nearo-production-5336`，基线 `fc916ecf6d`。规划 `/tmp/prod-plan-r4.md`。
本机所有测量数字一律标 **ENV: 不可作验收数**（机器有同机的其他负载，1 分钟负载 0.8–2.7 波动）；
但 harness 是确定性仿真时钟，同代码同 seed 的场景结果与本机负载无关，检查通过情况可作回归对照。
最终验收由验收方在空机做。

## 基线确认（M7-0 之前）

8 场景在本机复现了任务书的全部数字，逐位一致：

| 场景 | 检查 | 结果 |
|---|---|---|
| sweep | 5/7 | up-1440p 晚 11528 ms、up-4k 晚 5728 ms（与验收方实测上限一致） |
| loss20 / direct_blackhole / shared_uplink / real_time | 5/5、5/5、4/4、4/4 | 全过 |
| manual_1080p | 4/5 | display_follows_encode 372/468 = 79.5% |
| vp8 | 5/7 | up-1440p 晚 7114 ms、sweep-down-1080p 从未出现 |
| av1 | 6/7 | sweep-down-1080p 从未出现 |

合计 38/40 检查过。单测 153 全绿。

## M7-0 观测（commit d734c285ea）

**做了什么**
- `SessionStats` 加 `policy_health_hold`（quality policy 的 hold 位，timeline 每 100 ms 采样）。
- harness 报告 JSON 新增：`quality_changes[]`（每次分辨率换档的 usable/budget/reason 证据）、
  `estimate_counters`（估计器自身的计数：cap 写入原因、组探测判决、突发豁免等）、
  `wire_stats[]`（线缆自身每路径计数，含端点看不到的**队列尾丢**）、`stream_stats[]`（250 ms 编解码计数）、
  `nack_received_controlled` / `pli_received_controlled` / `pli_requested_controller`。
- `paths[]` 每项加 `bottleneck_group` / `acked_kbps` / `sent_kbps`。
- `--verbose` 打开 LS_VERBOSE（EST/GPROBE trace 到 stderr）。
- 新增 `modules/multipath/testing/switch_trace.py`：按场景把估计环→预算环→判决→显示逐环对齐，
  并读出 hold 区间内清零恢复钟的是哪根条、探测突发峰值。

**怎么验证**
- multipath_unittests 153 全绿。
- sweep / manual_1080p 两场景重跑，检查通过与基线完全一致（同一组 FAIL、同一批时间戳）。
- `--verbose` 输出确认（trendline 日志出现）。

**本机趋势数字（ENV: 不可作验收数；sweep, seed 7）**

switch_trace 的关键输出——规划 §0 的机制链在本机直接可见：

```
sweep-up-1440p expect 1440p at 6000 | usable>=15000k 6010 | budget>=12000k 6010 | verdict 17370 | shown 17528 (11528 ms)
sweep-up-4k    expect 4k    at 12000 | usable>=31250k 12010 | budget>=25000k 12010 | verdict 17570 | shown 17728 (5728 ms)
health hold stretches: 3710-16910 ms (133 samples, 82 clean) reset by: decode<0.90 x11, incomplete>1 x51, health<0.90 x12, probe peak 14802k
estimate counters: cap_writes_saturated=36, cap_writes_delivery=25, cap_keeps_quiet_merge=7, group_probes_carried=15,
                   group_probes_failed=0, group_probes_unissued=74, probe_burst_exemptions=510, demand_cap_waits=52, dissolves=0
wire: lost 721, queue dropped 1733, max queue delay 136 ms
```

三个规划假设全部坐实：
1. **升档慢的主项是 hold**：6000 ms 时估计和预算 10 ms 内就到了位，判决（verdict）到 17370 才来——
   正是 hold（3710–16910 ms，13.2 s）挡的。hold 期间恢复钟被 `incomplete>1` 清零 51 拍，
   探测突发峰值 14.8 Mbps（规划 §1.2 第 4 条的「探测突发残留清零恢复钟」）。
2. **组探测「队列增长即不定论」**：`group_probes_unissued=74` vs carried 15、failed 0——规划 §0.3 的
   「偏高的 cap 永远纠不回来」。
3. **启动安静合并**：`cap_keeps_quiet_merge=7`。

## M7-1 预算接管的 hold（commit 155e9d203e）

**做了什么**
- `quality_policy.cc`：hold 在位且恢复达标时，若过滤预算已低于**本 episode 被放弃的最高档**在
  start_fps 下的需求（`FpsNeedKbps(hold_rung_, start_fps)`）连续 500 ms（新配置
  `health_hold_release_ms`），hold 提前解除；任一拍不满足即清零重计。预算仍付得起死档时 8 s 照旧。
  `hold_rung_` 在降档时、降档前取值（降档后取就错了——单测抓出过这个 bug）。
- 黑窗（budget_known=false）与 unknown 证据拍都清 release 钟。
- 新增 4 个单测：提前解除 / 预算付得起时 8 s 照旧 / 双条件连续性 / episode 顶档取证。

**怎么验证**
- multipath_unittests 157 全绿（153+4）。
- 8 场景与基线逐项一致（同 FAIL、同时间戳）。

**本机趋势（ENV: 不可作验收数）**
- sweep 的 hold 仍是 13.2 s（3710–16910）没变——**这正是规划的预期**：hold 期间估计器虚高
  （timeline 显示 usable 冲到 92 Mbps、budget 73 Mbps ≥ 4k 门槛 25000），按 A 的语义「预算仍付得起
  → 8 s 照旧」。规划 §2 明确「A 单独不够，要配过驱 sighting（M7-3）和步内判决（M7-4）」把 cap
  打回诚实值，提前解除才会咬合。本提交先把语义和单测钉住。

## M7-2 死洞看门狗（下一提交点，已实现待提交）

**做了什么**
- `path_reassembler.{h,cc}`：`ReleaseRange` 给缺的序号记 `open_gaps_[seq]`；迟到包 / RTX 补上时擦除；
  Pump 超时的洞计 `dead_gaps` 并触发回调；洞的到期时间并入 pump wake。
- 顺手修了 `ReleaseRange` 的一个**既有 bug**：gap 记录在交付循环擦完 pending 之后才扫，导致整段
  序号（含已交付的包）全被记进 `released_gaps_`——RTX 去重（`RtxStillNeeded`）因此一直失真。
  改为在交付循环里同步收集 missing。
- `path_session.{h,cc}`：`MultipathSessionConfig::request_key_frame` 回调；`OnDeadGap` 限频
  一个等待期一次（等待期 = 2×最小活动 RTT + 200 ms，`MinActiveRttMs` 新增），计数
  `keyframe_requests_sent` 进 SessionStats。
- harness 与 `nearo/demo/demo_endpoint.cc` 接 `recv_stream->GenerateKeyFrame()`（在 session 队列上，
  即接收流的 packet sequence；PLI 经 DeferredRtcpTransport 延一跳发出，无重入）。
- 新单测 `PathReassemblerTest.DeadGapAsksForAKeyFrame`：窗口内不触发 / 到期一次 / 不重复 /
  RTX 或迟到包补上不触发。

**怎么验证**
- multipath_unittests 158 全绿。
- 8 场景：manual_1080p **display_follows_encode 372/468=79.5% → 428/447=95.7%**（目标 ≥88% 达标），
  接收端丢帧 90→0，最大显示间隔 3184 ms→452 ms；看门狗触发 67 次、限频后只发了 4 次关键帧请求。
- **已知回退**：sweep-down-1080p 从 1080 ms 变 3068 ms（>1500 门槛）。根因是估计器虚高持续
  （18000 砍容量后 usable 仍停在 89729、budget 70000 达 2.4 s），4k 挤在 30000 链路上产生 418 个
  死洞、3 次关键帧救援。这与 M7-2 无关的估计器病灶正是 M7-3（过驱 sighting）/M7-4（步内判决）
  的目标，先记下，待这两个提交后复查。

## M7-3 过驱 sighting（与 M7-2 合并提交，见下）

**做了什么**（`path_controller.{h,cc}`）
- 新配置 `group_overdrive_ratio = 1.5`、计数 `cap_writes_overdrive`。
- `SentKbpsAt(path, window, end_ms)`（原 `SentKbps` 变为转发）。
- sighting 分支：quiet merge 写下的 cap 标 `group_cap_unproven_`；探测 carried/failed 写、送达 sighting
  写都清除该标记。对未证实的 cap，若推送窗（300 ms，按 RTT/2 对齐）超过送达窗 1.5 倍，
  cap 直接按 1.1×送达写——不再等重丢包来纠正。安静合并、需求受限组（push=delivered）行为不变。

**效果（ENV: 本机趋势，sweep seed 7）**
- 启动 4k 崩溃消失（baseline: 1745 上 4k → 2845 崩 → hold 13.2 s；M7-3 后启动序列
  720p→1080p→1440p→4k→1440p→1080p 在 2.2 s 内完成，720p 驻留 4.4 s）。
- sweep-up-1440p / up-4k 首次通过；**死洞 418→0**（4k 不再挤爆链路）。

## M7-4 步内送达率判决 + M7-5 步长节奏（进行中）

**做了什么**（`path_controller.{h,cc}`）
- 新配置 `group_probe_duration_ms = 120`（原 40）；`FastTick` 在步末冻结各成员 `total_sent_bytes`。
- 判决改为步内：推送窗 [start, start+D]，送达窗 [start+RTT/2, start+D+RTT/2]（报告归因滞后
  RTT/2+队列，两端同移），按各自随机丢包地板补偿；carried ⇔ 送达 ≥ 0.88×推送；报告未盖住窗口
  延期最多 5 次。
- 失败步：cap = min(cap_before, 1.1×max(步内送达率, 步后送达率))；「队列增长 + 填充确实发出」
  算失败（不再恢复原值）；填充没发出仍是不定论。删除「连续 4 次失败解散」。
- carried 步只证明它实际推送的量：cap = max(旧值, min(抬升后, 1.1×推送率))。
- M7-5：失败步 300 ms 后重问（原 60 ms，回退到会形成 5-7 Mbps 探测洪水）；carried 后留
  D+2×RTT+50 观察间隔；500 ms 慢问只在策略不缺带宽时生效；`probe_burst_tail_ms` 150→50；
  策略缺带宽时步长 = clamp(下一档需求×1.10 − cap, 丢包感知下限×cap, cap)，失败步步长减半重试。
- **修了一个测量语义 bug**：报告把接收端累计值归到「报告到达时刻」，比字节真实到达晚
  RTT/2+队列，送达窗两端必须同移这个滞后，否则所有判决读 66-78%。

**已知问题（第 3 次迭代中）**：爬升节奏——首步按下一档需求×1.15 要价会超出链路余量，两根
门槛（0.88 送达比、15 ms 队列增长）都差 1-2% 判失败，之后同尺寸步骤死循环。已加失败步减半
记忆 + 步长余量降到 1.10，测量中。

## M7-3/M7-4/M7-5 探测判决的迭代与回退（如实记录）

M7-2 落地后 sweep-down 暴露的估计器虚高（砍容量后 usable 97420、budget 76503 持续 2.4 s、
探测流量为 0）是最后 4 个失败检查的共同根因。为修它做了三步，均在本机 8 场景复测：

| 状态 | sweep | vp8 | av1 | manual | 合计 |
|---|---|---|---|---|---|
| 基线 fc916ecf6d | 5/7 | 5/7 | 6/7 | 4/5 | 38/44 |
| +M7-2 看门狗 | 4/7 | 5/7 | 6/7 | 5/5 | 38/44 |
| +M7-3 过驱 sighting（m73） | **6/7** | 4/7 | 6/7 | 5/5 | 39/44 |
| +M7-4 步内判决 | 5/7 | 5/7 | 5/7 | 5/5 | 38/44 |
| +M7-5 步长节奏（m75/m76） | 5/7 | 4/7 | 4/7 | 5/5 | 38/44 |
| 回退到 m73 语义（最终，m79=fca9 5b2…ca1280ae） | **6/7** | 4/7 | 6/7 | 5/5 | **39/44** |

M7-4/M7-5 的诚实判决让系统「知道」每一步的真实答案，但两根门槛（送达比 0.88、
队列增长 15 ms）恰好卡在步长几何的边缘：首步按下一档需求×1.15 要价超链路 15-23%，
判决失败 → cap 不动 → 同尺寸步骤死循环；引入失败减半后爬升要多走一拍，
加上 0.88/15 ms 附近的读数抖动，阶梯来回振荡（sweep 一度 1440p↔1080p 每 350 ms 一次）。
按「同一问题 3 次重试」规矩停止，**回退控制器到 m73 语义**（保留 M7-2/M7-3 全部代码与
M7-4 期间顺手修复的两个 bug：ReleaseRange 的 gap 误记、报告送达窗口的 RTT/2+队列归因滞后
——后者在 m79 最终态里以同移窗口的形式保留在无过错路径上……更正：归因滞后修复随步内判决
一起回退，`SentKbpsAt` 与过驱 sighting 的窗口对齐保留）。

**最终态 39/44 检查，4 个未达**（全部同一根因：已证实的 cap 在链路收缩后只能等重丢包纠正，
sweep/av1 down 落 3001 ms；vp8 的奇偶校验开销使其在诚实估计下更早跌入 hold，up-1440p 13264、
up-4k 7464、down never）。数据与 M7-4 的完整判决日志（哪一步读了什么、为什么 0.88 差 1-2%）
已在上面各节，交验收方判断下一步（候选：步长要价改「剩余余量×0.8」、carried 门槛带
队列余量、down-cut 用探测直接问链路——m75 的 sweep-down 曾一次通过 945 ms）。

**偏离规划**：
1. M7-2 与 M7-3 合并为一个提交（改动在 path_controller 内交织，拆开会产生不可编译的中间点）。
2. M7-4/M7-5 未能按规划落地（净回退，已回退），M7-6 文档只写已落地行为。
3. 规划 §5 各提交点的 demo 3× 未逐点执行（本机负载另一条线占用，demo 门槛 load1≤0.5 大部分
   时间不满足），最终态做了 demo 3×（见下节）。

## M7-2 死洞看门狗 + M7-3 过驱 sighting（commit ca1280aee2，最终态）

**做了什么**（见上文两节；最终提交 = 回退 M7-4/M7-5 后的形态）
- 看门狗全套（reassembler open_gaps / RTX 补洞擦除 / 超时回调；session 限频关键帧救援
  `2×MinActiveRttMs+200`；harness 与 demo_endpoint 接 `GenerateKeyFrame()`）。
- `ReleaseRange` 既有 bug 修复（gap 记录移到交付循环内，不再把已交付包记成洞）。
- 过驱 sighting 全套（quiet-merge 的 cap 标 unproven，推送/送达 300 ms 对齐窗 1.5 倍即按
  1.1×送达写 cap，`cap_writes_overdrive` 计数；探测判决写 cap 不清除 unproven——与 m73 实测
  最优态一致：carried 只证明它推的量）。
- `SentKbpsAt(path, window, end_ms)`（推送窗对齐 RTT/2 用）。

**怎么验证**
- multipath_unittests 159 全绿（153 基线 + M7-1 4 个 + DeadGapAsksForAKeyFrame + OverdrivenFirstSighting）。
- 8 场景 39/44（基线 38/44），逐场景见「验收对照」。
- harness 8 场景跑两遍（m79 与 final）结果逐位一致（确定性仿真）。

## demo.sh 3 次（ENV: 本机趋势；机器非严格空机，同机的其他负载存在但 demo 闸门
   要求 load1≤0.5，三次分别 0.47 / 0.42 / 0.04）

| 次 | 稳态 fps（10s+） | min | 判定 | decoded/dropped | freezes |
|---|---|---|---|---|---|
| 1 | **61.5** | 41.1 | PASS | 1826/20 | 0 |
| 2 | **58.8** | 33.2 | PASS | 1770/106 | 1 |
| 3 | **61.1** | 36.2 | PASS | 1837/45 | 1 |

三次全部 ≥50 ✓（第三轮为 59.3/62.5/59.1，本轮同量级）。usable=0 断流：demo 的
`estimate_counters.blackout_holds=59 拍`全部落在收尾停机段（phases 表最后一段 720p/usable 0
在 31s 处，稳态窗外）；稳态窗（10–30s）内无 usable=0 相位。分辨率相位切换 4 次（第三轮口径 4–8 次 ✓）。
demo 每次换档证据（fps_changes / quality_changes 的 budget/need/overhead/reason）齐全。

## 验收对照（ENV: 本机，仿真时钟确定性结果 + 空载 demo；最终验收由验收方在空机做）

**1. multipath_e2e_harness 8 场景全 0 失败：未达标（39/44 检查，4 个 FAIL）**

| 场景 | 检查 | 通过 | 结果 |
|---|---|---|---|
| sweep (VP9) | 7 | **6** | up-1440p 6.9s ✓、up-4k 7.7s ✓（提前到档但持稳 ✓）、down-1080p 3001 ms ✗（>1500） |
| loss20 | 5 | 5 | ✓ |
| direct_blackhole | 5 | 5 | ✓ |
| shared_uplink | 4 | 4 | ✓ |
| manual_1080p | 5 | **5** | display_follows_encode **428/447=95.7%**（基线 79.5%，目标 ≥88% ✓） |
| vp8 | 7 | **4** | up-1440p 13264 ms ✗、up-4k 7464 ms ✗、down never ✗ |
| av1 | 7 | 6 | down-1080p 3001 ms ✗ |
| real_time | 4 | 4 | ✓ |

对照任务书的两件事：
- 「升档/降档不及时」：**sweep 的两个升档检查已修好**（基线 11528/5728 ms → 现在通过）；
  sweep/av1 的 down 仍 3001 ms（根因与数据见上节）；vp8 三项未过（其奇偶开销使诚实估计
  更早触发 hold，up-1440p 从基线 7114 变 13264——**这里有一处净退步**，数据如实列出）。
- 「显示跟不上编码」：**已修好**，79.5% → 95.7%，接收端零丢帧、最大停顿 3184→452 ms。

**2. demo.sh 3 次稳态 fps ≥50：达标**（61.5 / 58.8 / 61.1，见上表；ENV 标注如上）。

**3. 「不许静默降档」：达标**——quality_changes / fps_changes 每条带 budget/need/overhead/reason
（M7-0 起在 JSON 里可查）；本轮未新增任何不带证据的换档路径。

**4. 稳态窗内 usable=0 断流为 0：达标**（harness 场景无 steady 窗断流；demo 稳态窗无 usable=0
相位，blackout_holds 全在收尾）。

**5. 单测保持全绿：达标**——multipath_unittests **159**（153+6 新增）全绿；
nearo_lease_server_unittest 27 全绿（本轮未触碰 lease 代码，构建产物验证通过）。

**6. 不许改测试来迁就实现：达标**——harness 的 switch 检查时刻（kSwitchBudgetMs=1500）、
80% 门槛均未动；新增 6 个单测全部钉新行为。

**提交点**：M7-0 d734c285ea / M7-1 155e9d203e / M7-2+M7-3 ca1280aee2 / M7-6 9ba3bfce16
（M7-4/M7-5 未落地，见迭代与回退一节）。

**交给验收方的判断事项（本轮新增）**：
1. down 路径（sweep/av1 3001 ms）：已证实的 cap 在链路收缩后只能等重丢包纠正。M7-4 的
   步内判决能 600 ms 内纠回（m75 sweep-down 曾 945 ms 通过），但其净效应为负（振荡）。
   候选方向：只保留「失败步按 1.1×max(步内送达, 步后送达) 写 cap」这一条（不带步内 carried
   门槛改动），或 down-cut 时用一次探测直接问链路。完整判决日志见 m76 运行记录描述。
2. vp8 的三未过：其奇偶校验开销在诚实估计下使 1440p 档在 15000 链路上处于过载边缘
   （推 16500 进 15000 + 探测突发 → loss 0.16-0.2 → 硬退避螺旋 → hold 8 s）。诚实落点
   可能是 1080p 或「1440p 但需要更小的探测突发」。与规划 §8.1 同源，需要产品决定。
3. sweep-up-4k 在 7.7 s 提前到档（链路 15000 时预算曾短暂 ≥25000）且持稳到 18 s——检查通过，
   但「提前到档」是否符合产品预期请一并确认。
DONE
