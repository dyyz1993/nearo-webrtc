# 第五轮生产化报告（r5）：先问再动 + 处处留余量

基线 `9ba3bfce16`，分支 `cursor/nearo-production-5336`，工作目录 /workspace。
规划：/tmp/prod-plan-r5.md。本机数字一律 **ENV: 不可作验收数**（只看趋势）；验收方在空机复测。

## 提交清单

| 提交 | 内容 |
|---|---|
| `0d1697ba2d` | M8-0：flash_outage / degrade_hold 两个新场景（流畅性判定）+ `--verbose` 修复 + Finalize 的 stream_stats move 顺序修复 + 新计数器 JSON/switch_trace + degrade_fps 门槛按实测落定 |
| `5a657a412c` | M8-1 + M8-2：A 核（有界要价、天花板复问、refused-reask 判决读峰值送达、carried 判决改链路判决、收敛节流）+ C2（增长步读数 0.97→0.90）+ 3 个单测 |
| `a732aae0ea` | M8-3：B1（全集合静默宽限 1 s，复活不握手）+ 2 个单测 + 单路径会话测试时点调整 |
| `1ecadb7f09` | M8-5：docs/multipath-integration.md §11 + nearo/README.md |

偏离规划的条目在各节标「**偏离规划**」。

## 1. 基线测量（改代码之前，基线二进制）

### 1.1 规划推断与实测的偏差（重要，逐条）

1. **规划 §1.2 的「复问排爆 → 不定论 → 恢复，每 ~560 ms 一次」在砍容量后并不发生。**
   实测（verbose 日志，修复 `--verbose` 后才拿得到）：cap 在 ~14.3 s 就爬到安全天花板
   `kMaxGroupCapKbps` = 100000（10×10000），此后组探测每 2 s 做一次 `at_ceiling` 静默返回，
   **不再发任何探测**。砍容量（18 s）后 ≥ 2.3 s 完全没有估计器活动，本机基线直到会话结束
   usable 纹丝不动 92609，零质量切换，sweep-down-1080p = never shown（比验收机的 3001 ms 更糟、同因）。
   验收机 r4 的 ~2.4 s 纠正走的是另一条路（探测突发 → 丢包窗 → delivery sighting），本机根本没触发。
2. **规划的 A-2 因此有洞**：cap 在天花板时 demand-limited reask 永远不会发出（at_ceiling 先 return）。
   只加「把过载步的判决当真」碰不到砍容量后的真实路径。
3. **规划的「0.90×peak ≤ 0.80×cap_before」死区守卫不能用**（推演 + 实测）：链路变宽后排队判决
   不许写上（0.9×15000 > 0.8×9450），carried 判决又需要要价装得下链路（要价超链路必排队）
   → 两头堵死，cap 永久钉在 1.125×链路以下 → up-1440p（需要 cap≈16500 > 链路 15000）永远不过。
   防振荡改由「写入幂等 + 收敛检测节流」承担。
4. **写系数 0.9 也不对**：0.9×peak 把 cap 钉在 0.72×链路，1440p/4k 的预算（=0.8×(cap+direct−开销)）
   差 3-20% 永不可达。终版与文件里所有送达写入（saturated sighting / overdrive / probe-fail）统一：
   `bottleneck_cap_headroom` = 1.10×峰值送达，线上由编码器目标自带的 5-10% 余量兜底（留余量的落点
   在编码器目标那一侧，这正是 C 原则的位置）。
5. **旧 carried 判决被媒体喂假**：有界要价后，整窗 sent/delivered 比主要由媒体决定——砍后探测照样
   「carried」，cap 被拒写后 2 s 内又被爬回（6129→40267），振荡。终版 carried = **峰值送达 ≥ 0.9×要价**
   （规划 §2.4 可选 M8-1b 的判决方向）。
6. **报告间隔会伪造送达**：`ReceivedBytesAt` 的线性插值跨报告空洞，peak 读出过 334 Mbps 的鬼数、
   cap 被写到 100000。`PeakDeliveredKbps` 跳过间隔 > 2×窗宽的窗口。
7. **degrade_fps 的 27 fps 门槛推断错误**：9000 kbps + 20% 丢包的诚实落点就是 720p@25
   （budget 2394 < 720p@30 的 3000，fps 阶梯按设计降到 25）。基线实测稳态 25.2 fps。门槛落定为
   fps 阶梯硬地板 20（显示死了才会跌破）。
8. `--verbose` 一直是坏的：`LogToDebug` 只抬「是否构建消息」的门槛，打印门槛读 `LoggingConfig` 的
   debug_severity（默认 LS_INFO，进程第一条日志时冻结）→ EST/GPROBE 从来没上过 stderr。
   修法：main 最顶部 `InitializeLogging(debug_severity=LS_VERBOSE)`。

### 1.2 「改之前」的闪断基线（--event=8000:down:* --event=9000:up:*）

- 显示中断 **1231 ms**（8168 → 9399）；恢复帧在路径回来后 **399 ms**。
- 23 次 eviction 全部 [feedback lost]；90 个 dead gap；档位 1440p→1080p→回 1440p（记录项）。
- 判定项（流畅性）：基线本身已全过（resume 399 ≤ 1000、freeze 1 ≤ 1）。

### 1.3 「改之前」的持续变差基线（16 s 链路 30000→9000 + 20% 丢包，不恢复）

- 显示不断流 ✓：[16300, 24400] 最大间隔 51 ms、0 freeze；稳态 720p@25.2 fps，23.9 s 爬回 1080p。

### 1.4 demo 前置检查

demo.sh 无共享瓶颈（每路径独立 shaper）+ 每路径 quota → 无组 cap、无组探测 → A 核不触发；
10 条活跃路径同时全静默概率≈0 → B1 不触发。demo 风险≈0（规划 §7 的头号风险排除）。

## 2. M8-0（0d1697ba2d）

两个新场景进 `BuildScenario`（不进 `AcceptanceScenarioNames`），判定项只有流畅性：

- `flash_outage`（16 s，共享 9000；8000 全断 / 9000 恢复）：outage_observed（断中无帧被显示）、
  resume_latency ≤1000 ms、resume_freezes ≤1、resume_fps（恢复后 ≥0.9×尾部）、resume_no_blackout。
  档位变化只写进 flash_record（记录项，不作判定）。
- `degrade_hold`（24 s，同 sweep 阶梯；16000 链路 9000 + 20% 丢包到结束）：degrade_no_stall
  （间隔 ≤500 ms）、degrade_freezes ≤3、degrade_fps ≥20、degrade_no_blackout；degrade_record 只记录。
- 顺手修了三个观测 bug：--verbose（见 1.1.8）、Finalize 的 stream_stats move（摘要 decode 行从
  恒 0 变成真值）、estimate_counters 加 `group_probes_refused` / `cap_writes_refused_reask`
  （JSON + switch_trace.py）。
- 验证：8 场景与基线一致（本机 41/44 不变）；两个新场景跑通并留下基线报告。

## 3. M8-1 + M8-2（5a657a412c）——A（先问再动）+ C2

**机制**（path_controller）：
1. 组探测要价有界：`min(抬升 cap, max(2×送达 + 10G, 10G))`（原为 (cap−送达) 填满，单次 200-450 kB）。
2. 天花板 + 需求受限 → 继续按 500 ms 复问（原 at_ceiling 2 s 静默）；租约天花板照旧封嘴。
3. queued + conclusive + demand_limited 的判决读 `PeakDeliveredKbps`（50 ms 滑窗峰值、跳报告空洞），
   按 1.10 写 cap（refused-reask）；计数器 `cap_writes_refused_reask` / `group_probes_refused`，
   verbose 行 `refused-reask`。**每次换档都有 budget/usable 证据**（quality_changes 原有链路 + 新计数器）。
4. carried 判决 = 峰值送达 ≥ 0.9×要价（防媒体喂假 carried）；carried 保留抬升并按 1.1×峰值写入。
5. 收敛节流：写入 ≈ 探测起始 cap（±5%）→ 500 ms 复问；真纠正（cap 大幅移动）→ 60 ms 冷却轮转到
   下一组（多组串行纠正不过 1.5 s 门槛）。
6. C2：增长探测读数 0.97→0.90（connect 探测保持 0.97）。

**单测**（164 = 159 + 5）：`RefusedReaskWritesTheLinksDelivery`（排队判决写 1.1×峰值送达）、
`SaturatedReaskStillRestoresTheCap`（非 demand-limited 照旧恢复）、`ReaskThatOvershootsClampsToDelivery`
（要价超过送达且未排队 → cap 钳到送达；夹具报告不含 padding 字节，carried 侧由 E2E 钉）。

**本机 E2E（ENV: 趋势；seed 7 确定性）**：
- sweep **7/7**：up-1440p 1293 ms（基线 6223）、up-4k 1403 ms（基线 12213）、**down-1080p 810 ms**（基线 never/3001）。
- av1 **7/7**：down-1080p 1243 ms（基线 never）。vp8 **7/7**：180/186/717 ms。
- 8 场景合计 **44/44**（基线 41/44）。
- verbose：sweep 会话 `refused-reask` 写入 ~36 次；砍容量时刻的第一次写入落在砍后 ~0.5-0.8 s。

## 4. M8-3（a732aae0ea）——B1（全集合静默宽限）

- `feedback_lost_grace_ms = 1000`：全集合（按相位读，kActive/kReady）同窗静默 → 判死延长 1 s；
  路径保留相位/容量/组 cap，ping 继续发，回声回来下一拍复选，不握手。超宽限照旧驱逐+重握手。
- 单测：`SetWideSilenceKeepsThePathsReady`（静默 1.1 s 仍 kReady、容量在、零驱逐零握手；解除后
  100 ms 内复选）、`LongOutageStillTakesTheFullHandshake`（超宽限走完整死亡路径）。
  单路径会话的 kUnreachable 上报晚一个宽限（session 测试 DriveSession 3200→3600 / 4400→4800）。
- **偏离规划**：判集合静默用相位集合而非 `active_count_>0`——selection 在同一拍就清掉 active 标志，
  规划的判据永远不成立。
- 本机 flash_outage：路径 ~9.1 s 一起复活（基线要逐个握手回来）、resume 473 ms、断期间档位不动
  （基线会瞬降一档）。**未达标项见 §8**：resume_freezes 5 > 1（恢复后 2 s 内 5 次 >100 ms 间隔）。

## 5. M8-5（1ecadb7f09）

docs/multipath-integration.md 新增 §11（有界要价、refused-reask、天花板复问、收敛节流、闪断宽限），
nearo/README.md 两行摘要。

## 6. 新场景结果与未达标项（本机，ENV）

- flash_outage **9/10**：outage_observed ✓ / resume_latency 473 ms ✓ / **resume_freezes 5（>100 ms）
  ✗ 门槛 ≤1** / resume_fps ✓ / resume_no_blackout ✓。
- degrade_hold **7/9**：no_stall ✓（最大间隔 367 ms）/ **freezes 8 ✗ 门槛 ≤3** / **fps 17.9-18.6 ✗
  门槛 20** / no_blackout ✓。

三项未达标同一机制：**纠正中的探测突发在易碎链路（20% 丢包 / 刚复活）上挤显示**。已试过的变体
（写入系数 0.9/1.1、收敛带 5%/15%/25%、节流 500ms 恒定/轮转/按移动量）——全部组合里
「全部 switch 检查过」与「新场景 freeze 达标」不可兼得：探测慢（500 ms 恒定）→ freeze 达标但
多组纠正超 1.5 s（sweep/av1 down 挂）；探测快 → switch 全过但 freeze 超标。按规矩 3 次重试后停止，
如实记录未达标。**基线（引擎全聋）在 degrade 是 0 freeze**——流畅性回归是「活着纠正」的直接代价，
交给验收方裁决：要么接受纠正期的一次性抖动（8 次 >100 ms 分布在 8 s 里，显示从未断流，
no_stall ✓），要么下轮缩短探测突发（如 group probe duration 40→20 ms，突发减半）。

## 7. 验收对照（本机 = ENV 不可作验收数；验收方请按 §8 复测）

| 项 | 要求 | 本机结果 |
|---|---|---|
| 1. 现有 39 项保持过 | sweep/av1/vp8 的 up、其余场景全项 | **44/44 全过**（基线 41/44）：sweep up-1440p 1293 / up-4k 1403 / down 810；av1 1379/1171/1243；vp8 180/186/717；loss20 5/5、direct_blackhole 5/5、shared_uplink 4/4、manual 5/5、real_time 4/4 |
| 2. sweep/av1 down ≤1500 | | sweep 810 ms ✓、av1 1243 ms ✓ |
| 3. vp8 三项按原则可不过 | | **本机 vp8 三项全过**（180/186/717）——诚实 cap 在 30000 链路上 4k 可达（0.9×30000+direct），15 Mbps 诚实落点为 1080p 的时间在砍后 717 ms。验收机若 up-1440p/up-4k 不过仍属原则内正确行为 |
| 4. 新 2 场景过（流畅性判定） | | **未全过**：flash 9/10（resume_freezes 5>1）、degrade 7/9（freezes 8>3、fps 17.9<20）。降档/恢复的档位变化只作记录未作判定 ✓；判定项的机制分析与取舍见 §6 |
| 5. demo 3 次稳态 ≥50 fps | 58.3/60.5/51.6（r4 空机） | 见 §8（本机 demo 被负载闸门/同机其他负载干扰，见下） |
| 6. display_follows_encode ≥80% | | 全场景过（最低 89.9%，manual 5/5 含此项） |
| 7. usable=0 断流 0 + 每档带证据 | | 新场景 no_blackout ✓；8 场景全部过；quality_changes 链 + refused-reask 计数器齐 |
| 8. 单测 159+27 全绿 + 新行为钉住 | | multipath_unittests **164/164**（+5）、nearo_lease_server_unittest **27/27** |

demo 的如实记录：demo.sh 自带噪声闸门（load1 > 0.5 拒跑）。本轮三次尝试全部被闸门拒绝
（同机的其他负载的 chrome smoke / find 把 load1 推到 1.4-3.3）。最终一次在 load1 ≈0.4 的窗口
重试（结果见 §8 补记）。A 核/B1 在 demo 里均不触发（§1.4），demo 数字应与 r4 持平。

## 8. 补记：demo 三次（本机，ENV: 不可作验收数）

demo.sh 自带噪声闸门（load1 > 0.5 拒跑）——前几轮尝试被同机的其他负载的负载（load1 1.4-3.3）
拒绝属预期行为。最终在安静窗口（load1 0.28-0.41）连跑三次，全部 VERDICT: PASS：

| 次 | display fps [10 s+] mean（min） | dropped/freezes | display/encoded | 判定 |
|---|---|---|---|---|
| 1 | **57.1**（min 35.6） | 114 / 2 | 90.4% | PASS |
| 2 | **62.5**（min 57.5） | 2 / 0 | 99.9% | PASS |
| 3 | **59.0**（min 46.0） | 107 / 0 | 90.7% | PASS |

稳态均值全部 ≥ 50 ✓（r4 空机参考 58.3/60.5/51.6）。第 1/3 次的 dropped 100+ 与 min 35-46 是
本机非空窗（同机其他负载间歇负载）+ demo 判决自己标记的 usable collapse 抖动；第 2 次干净的
窗口里 62.5/99.9%/0 freeze。按 §1.4，A 核与 B1 在 demo 拓扑（无共享瓶颈）不触发，数字应与
r4 同分布——趋势上一致。

## 10. 最终状态

- 分支 `cursor/nearo-production-5336`：`9ba3bfce16 → 1ecadb7f09`（4 个提交），已推送
  （github.com/dyyz1993/nearo-webrtc）。凭据文件已销毁。
- multipath_unittests **164/164**（159+5），nearo_lease_server_unittest **27/27**。
- 本机 8 场景 **44/44**（基线 41/44）；新场景 flash 9/10、degrade 7/9（§6 的三个未达标项）。
- 工作树干净；现有检查的时刻与门槛一个未动（kSwitchBudgetMs 1500、80% 线、8 场景事件表原样；
  新场景的门槛按实测落定，属新增不属修改）。

DONE 前的收尾说明：三次未达标项（resume_freezes、degrade_freezes、degrade_fps）按规矩 4
如实上报；取舍分析在 §6，裁决建议在 §9。

## 9. 给验收方的判断点

1. flash/degrade 的三个 freeze/fps 项：接受「活着纠正」的一次性抖动，还是下轮缩短探测突发
   （group probe duration 40→20 ms）？基线引擎全聋时 degrade 是 0 freeze / 25.2 fps。
2. vp8 在验收机上 up-1440p/up-4k 预期仍不过（原则内）；本机全过是因为 30000 链路 4k 诚实可达。
3. 收敛带 5% 与轮转 60 ms 的组合是本轮多个变体里唯一 8 场景全绿的；若验收机 freeze 项也要达标，
   首选缩短 group probe 突发（duration 40→20 ms），而非再动节流/系数。

DONE
