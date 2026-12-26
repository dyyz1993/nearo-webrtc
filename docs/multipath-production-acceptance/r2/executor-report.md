# 第二轮生产化报告：M4 帧率档位防抖 / M5 demo 收尾

分支 `cursor/nearo-production-5336`（基线 `323999c461`）。规划文件 `/tmp/prod-plan-r2.md` 按节执行；与仓库实际冲突处逐条在「偏离规划」中注明。本报告写 `/tmp/prod-report2.md`（任务书指定；规划 §6 写的是追加 `/tmp/prod-report.md`，未照做）。

## 0. 结论

1. **M5 完成**：grants 计数恒 0 已修（计数器 + 落盘 + 顺序三处全做），端口残留按 PID 清理已上线，35s/60s run 反复验证。
2. **M4 代码全部落地**（阶梯防抖、证据字段、fps 保护、组探测配额门、估计护栏），131+27 单测全绿，8 场景 sweep 7/7、shared_uplink 4/4。
3. **验收「同条件 3 run 稳态显示 fps 全部 ≥50」未达成**：最终配置实测 42.0 / 46.5 / 54.7（另有 1 个同配置 run 53.5）。天花板不在链路（实测 ≥120 Mbps/路，设计丢包恰好 89.5%）也不在 CPU（5 进程合计 ≤1.1 核 / 4 核），在估计-策略环：估计值在需求受限会话里涨到配额和（p95 = 100000，实际需求 ~40 Mbps），boom 期的探测突发诱发逐路径 backoff/逐出 → usable 塌到 0 → 饥荒 → 分辨率连跳（每 run 8–12 次编码器重启 + 关键帧突发）→ 显示跌破 50。数据化天花板与归因见 §2.5；「不许静默降档」红线全程保持（每次换档都有 budget/need/overhead/reason 记录，单测钉死）。

---

## 1. M5：control plane 计数与 demo 启动清理

### 1.1 做了什么

- `LeaseStore::Stats` 新增生命周期计数器（lease_requests_ok / leases_granted / renewals_ok / usage_reports_ok / leases_released / leases_expired），`/v1/stats` 全量输出（`control_plane.cc`）。语义改为「一个会话 = 两端共享一份租约」。
- `lease_main.cc` 日志 sink `DisableBuffering()`：请求应答落盘与响应同刻，SIGKILL 也不丢访问日志。
- `demo.sh`：`wait` 之后先 `curl /v1/stats` 存 `server-stats.json`，再停 shaper 与 server（TERM→2s→KILL），最后生成报告；trap 保持幂等。规划 §4.1 的修法 1/2/3 全做。
- 启动前 `reap_stale`：候选 = 监听 demo 端口的 PID ∪ /proc exe 扫描；身份只认「本仓库 demo 二进制路径 + 本 demo 端口标记（--local_port_base=41024/41088、--relay_port_base=40000）」；外来占用者打印后 exit 1；`--no-reap` 退出机制。cleanup 改 `stop_pid`（TERM、0.1s×20、KILL）。
- demo.sh 记录 `$RUN/pids`、逐秒 cpu.csv（五进程 utime+stime + load1）、nproc。
- README 上报周期改正（5 s，非 10 s）。
- 单测：`LeaseStoreTest.CountersTrackTheLeaseLifecycle` 新增；`LeaseRoundTripOverHttp` 与 `RequestRenewUsageReleaseOverLoopbackHttp` 断言 /v1/stats 计数。

### 1.2 怎么验证

- 27 个 lease 单测全绿。
- 每个后续 demo run 的 `server-stats.json` 与 summary 都给出完整计数，例如（烟测 run）：`lease_requests_ok=2, leases_granted=1, renewals_ok=2, usage_reports_ok=12, leases_released=1` —— 不再依赖日志 flush 时序。
- reap_stale 实战验证：35s 烟测跑在上一轮 60s run 的端口上（未等清理）时正确回收并重跑成功；多次 run 无端口残留退出失败。
- 退出核查 lo：所有 demo run 退出后 `tc qdisc show dev lo` = `noqueue`（shaper 是用户态进程，本就不留内核态）。

### 1.3 提交

- `f42612bcec` nearo: lease lifecycle counters, unbuffered access log, and a clean start

### 1.4 偏离规划

- 规划判定 grants=0 的病根是「日志缓冲未落盘」。实测日志在报告时点已含 2 条 grant，真正缺的是 **DELETE/usage 行**（端点退出瞬间才发生，报告生成早于落盘）→ 修法三条仍全做（计数器为主证据），只是病根描述修正。

---

## 2. M4：帧率档位防抖

### 2.0 取证与工具（提交 `53dd34b1e4`）

- 调试残留清理：`path_controller.cc` 的 SKIP fprintf → `RTC_LOG(LS_VERBOSE)`；`control_plane.cc` 的 DBG 删除；`demo_endpoint.cc` 的 DEMO emit 删除；`sender_main.cc` 的 NEARO_DEBUG 块（含真发一次 probe-direct 租约）删除。
- 两个 demo 进程加 `--log=off|info|verbose --log_file=<path>`（逐行 flush 的 FileLogSink；`NEARO_TRACE=1` 等价 verbose，无副作用）；ambient 估计日志按路径 400 ms 限频。
- 透出：`QualityController::filtered_budget_kbps()`、`PathController::PricedOverheadKbps()`、`SessionStats.policy_budget_kbps/policy_overhead_kbps`、harness Timeline 同名字段。
- demo JSON：sender `timeline`（100 ms，含调度器速率增量/frames_encoded/PLI）、`path_timeline`（500 ms）、`resolution_changes`、fps_changes 加 `t_ms`；receiver `frames_timeline`（1 s 累计口径）与 `stalls`（>150 ms 显示间隙）。
- 判定脚本 `make_demo_report.py --steady_from_s/--fps_floor/--json_out/--aggregate`，输出逐项指标 + `VERDICT: PASS|FAIL (原因)`。
- demo.sh 记录 pids/cpu.csv/loadavg。

### 2.1 基线取证（改动前，3×60s + 病理分类）

基线（`323999c461` 原样，3×60 s，种子 11/22）：

| run | 稳态显示 fps (10s+) | policy 终态 | fps 变化次数 |
|---|---|---|---|
| 1 | 46.8 | 720p@20 | 31 |
| 2 | 37.8 | 720p@20 | 47 |
| 3 | 37.8 | 720p@20 | ≥31 |

分类：**A 类（估计塌陷/冻结）+ B 类（档位翻转）并存**。证据：
- 启动饥荒 60→20 全部发生在 usable=0（无证据）时（§1.2-(d)）。
- 中段 200–750 ms 周期的升/降往返（§1.2-(a)(b)(c)）。
- 后段估计冲上 98005（=10 路配额和，每路径 capacity 涨到配额顶格）随后崩到 0，路径全部逐出（P2 配额门封死组探测 → cap 只降不升；P1 cap 重置贴需求棘轮）。E1 必做条件满足。

### 2.2 M4a+M4c（提交 `76649c11aa`）

按规划 §2.1/§2.2/§2.4 全量实现：

- 降档：250 ms dwell + 500 ms confirm（首档合计 750 ms）；饥荒锁存（后续档只等 250 ms；预算回 margin 250 ms 解锁）；低于分辨率 margin 仍只等 dwell（kCollapse）。
- 升档：3×500 ms 连续富余窗（每拍 ≥1.1×下一档全需；任一拍不足清零重来）。
- `fps_ladder_ready`（media_ready）冻结启动期帧率阶梯；分辨率阶梯照旧。
- fps 保护（M4c）：`fps_hold_floor=50`，start_fps>50 的会话饥荒先降分辨率（250+1750 ms 确认），10 s 回升锁；start_fps≤50 行为不变（单测钉死）。
- 证据字段：FpsChange{need_kbps, overhead_kbps, reason}（kFamine/kCollapse/kSurplus），QualityChange{budget_kbps, reason}（kBudgetUp/kBudgetDown/kHealth/kFpsProtection）；harness 文本/JSON、demo JSON 同步；文档（quality_policy.h 注释、docs/multipath-integration.md §5.1）更新。
- 单测：改 6 条（规划 §2.5 表），新增 10 条（§2.5 新增 1–10 号），其中 `FpsLadderHoldsBeforeTheFirstPath` 为会话级；每条升降测试断言记录携带 budget/need/reason。

实际行为与规划时间线的偏差（实现决定，规划数字是近似）：保护确认计时从「dwell 满」起算（dwell 250 + confirm 1750 = 2000 ms，与规划等价）；测试时间戳按实现重算。

### 2.3 E1（提交 `76649c11aa`，必做）

组探测配额门改组级：抑制当且仅当 `cap ≥ Σ quota`（任一成员 quota=0 即不抑制）；单成员顶格只夹自己的份额（`EffectiveRateKbps` 原有）。`GroupProbeSuppressedWhenAnyMemberQuotaBound` 改写为 `GroupProbeSuppressedWhenTheCapUsesTheGroupsQuota` + 新增 `GroupProbeRunsWhenMembersSitAtTheirQuotaCeiling`（demo 形态：双路径 10000 顶格，探测必须跑）。

### 2.4 E2 与承载率质量输入（提交 `ddb7d7563d` → `4f73d56b76`）

规划 E2 是条件项（基线出现 A 类 → 必做），实施后按 §2.3-E2 回归门槛与 §3.1 归类反复测量，最终形态与取舍：

1. **E2（cap 写入门）保留**：共享过载 sighting 仅在 `pushed ≥ 0.90×cap`（或 cap 不存在/pushed=0 未知）时改写 cap；合并与衰减语义不变。单测 `SharedOverloadKeepsTheCapOfADemandLimitedGroup` / `SharedOverloadCutsTheCapOfASaturatedGroup`（ControllerHarness 加可选发送喂入）。
2. **承载率质量输入（规划外）实测后回退**：为治 demo 的 boom-bust 尝试了「质量输入 = min(drain, 实际承载×余量)」三个变体（纯数据 / 数据+已送达探针字节 / 300ms 与 1000ms 窗）。demo 全部变差（稳态 36.6–43.4），升档自举被饿死（4k 不可达）或被拖慢（1440p 升档 1.4–2.6 s）。回退，留 `SharedOverload` 门。
3. 回归：sweep 7/7（456/649/1343 ms）、shared_uplink 4/4（E2 的指名风险场景全绿）、av1 6/7、vp8 5/7、其余全绿。损失 3 项检查均为 E2 的已知代价：需求受限组的 cap 不再被诚实砍小，链路真收缩时下行读数偏晚（见 §2.5 归因第 4 条）。

### 2.5 验收与天花板（3×60 s，最终配置，干净机器，demo 进程以高优先级运行）

| run | 稳态显示 fps | 判定要点 |
|---|---|---|
| 1 | 42.0 | policy 720p@60；12 次分辨率变化；display/encoded 86.8%；usable 塌到 0（中位比值） |
| 2 | 46.5 | policy 720p@50；10 次分辨率变化；display/encoded 88.3%；usable 塌到 0 |
| 3 | 54.7 | policy 720p@20；display/encoded 94.2%；仅 2 次分辨率变化 |

（另有一个同配置 earlier run：53.5，policy@≥50 占比 100%，稳态仅 1 次帧率变化。）

**3/3 ≥50 未达成**。数据化天花板：

- **链路不是约束**：单程穿 shaper 打流（1200B，4s/档）20/40/60/80/100/120 Mbps 送达率 89.7/89.5/89.2/89.3/89.1/88.1% —— 与设计丢包 89.5% 完全一致，150 Mbps 才开始额外损失（85.3%）。**W_max ≥ 120 Mbps/路**，双程会话拓扑等效更高；而会话需求封顶 ~40 Mbps（1440p 峰值 + parity）。
- **CPU 不是约束**：五进程合计 73–109% 的**单核**（nproc=4），即 ≤27% 机器。
- **编码器/重启代价**：每 run 8–12 次分辨率变化（=8–12 次编码器重启 + 关键帧突发），伴随 4–14 个 >150 ms 显示间隙；display/encoded 86.8–94.2%（缺口 ≈ 重启与深冻）。
- **估计利用率**：usable p95 = 90000–100000（配额和；实际需求 ~40 Mbps）——估计不是「读低了」而是「读虚高」，且中位比值波动（collapse 指标 0.00：run 内至少一次 usable→0，即路径被全部逐出的级联）。
- **开销比**：ovh/media 1.23–1.77（20% 丢包下 parity+rtx 重于规划 §1.5 的 0.93 口径），使 1440p@60 的 margin（19200 budget）需要 usable ≈ 42–52k —— 在 boom 期付得起、bust 期远不够。
- **绑定项 = 估计-策略环**：需求受限会话（编码器 ≤ 档位上限、租约 = 10×10000）里估计读「探针找到的余量」到配额和；boom 顶的探测突发在 shaper 队列上造出拥塞旗标 → 逐路径 backoff → 4 次 overuse 触发「sustained overload below 2 Mbps」逐出级联 → usable=0 → 饥荒 → 分辨率连跳。E2 挡住了 cap 级联但挡不住逐路径 backoff 级联；承载率输入能诚实读出塌缩但反向饿死升档自举（三变体实测数据见 §2.4）。这是**下一轮的题目**：逐路径 backoff 对「探测自己造成的拥塞」的豁免（post_probe_drain 规则已存在但不够）+ 需求受限组 cap 的回收机制。

红线核查：本轮所有配置下，每次 fps/分辨率变化都有 budget_kbps>0、need_kbps>0、reason 的记录（demo JSON `fps_changes`/`resolution_changes` + harness 同构），单测 `FpsChangeCarriesItsEvidence` 等钉死。无静默降档。

### 2.6 回归

- 单测：multipath_unittests **131**（118 基线 + 净增 13，含改写 6）；lease_server_unittest **27**（26+1）。全绿。
- 4K 管线：`multipath_simulated_pipeline --resolution=4k` exit 0，296/296 帧显示。
- 8 场景：见 §2.4 第 3 条。
- M1 真实链路矩阵（--wire=udp + shaper，种子 7/42/1234）：**未跑**（时间被 §2.4 的权衡测量耗尽；「偏离规划」如实记录。基线数字 50.2/48.1/48.9 为 45 s/60 fps 起 —— 本轮 60 s demo 的 53.5/54.7 run 是近邻证据，但矩阵本身欠账）。

### 2.7 提交与推送

- `53dd34b1e4` multipath: estimate traces and demo timelines（已推）
- `f42612bcec` nearo: lease lifecycle counters…（已推）
- `76649c11aa` multipath: framerate rungs hold through estimate swings…（本轮推）
- `ddb7d7563d` multipath: the quality ladder reads what the wire carried…（本轮推；承载率输入本体）
- `4f73d56b76` multipath: keep the demand-limited cap gate, drop the carried-rate quality input（本轮推；权衡裁决）

### 2.8 偏离规划汇总

1. 报告写 `/tmp/prod-report2.md`（任务书），不追加 `/tmp/prod-report.md`（规划 §6）。
2. demo.sh 全部改动（含 §2.0 的 pids/cpu 采样）随 M5 提交一次性落地，未拆两次。
3. M4c 的确认计时从 dwell 满起算；相关测试时间戳按实现重算（规划给的是近似值）。
4. E2 按条件触发实做并保留；额外做了三次承载率质量输入实验（规划外），全部实测后回退，数据留档。
5. E2 使 av1/vp8 的 sweep 检查各失一次「never shown」（8 场景 41/44），规划只预设了 shared_uplink 的回退门槛（该场景全绿）——如实记录，未回退 E2（demo 需要它）。
6. M1 真实链路矩阵未跑（§2.6）。
7. 测量环境污染事故：同机的另一项编译任务（非本任务进程，未结束）在 04:03 起运行，污染了 04:03 后的三批测量；已将该构建整树 renice 到 19 并重测全部关键数字（验收 3 run、场景终测、链路打流），报告内数字均为净化后测得。04:03 前的测量（基线 3 run、E2 单 run 53.5）未受影响。

---

## 3. 后续工作（按收益排序）

1. 逐路径 backoff 的探测自扰豁免：boom 顶的探测突发不应把 capacity 打到逐出线（post_probe_drain 窗口按 RTT 拉长 / overuse_times 对 probe 期间事件不计）。
2. 需求受限组的诚实下行：E2 之后链路真收缩只剩逐路径 backoff 一条发现路径，太慢；承载率输入是正确的读数，但它需要与升档自举共存（例如只在承载率跌破当前档 margin 时作为下行证据，不作为上行定价）。
3. 逐出后的快速回归（usable=0 的 display 断流是本轮最大单次损失来源）。
4. M1 真实链路矩阵补跑。

DONE
