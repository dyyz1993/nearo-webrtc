# 第三轮生产化报告：M6 估计-策略环修复

分支 `cursor/nearo-production-5336`（基线 `632dea4398`）。规划 `/tmp/prod-plan-r3.md` 按节执行，冲突以仓库实际为准，偏离逐条注明。追加规矩（验收方 2026-12-24 20:40）全程遵守：不动别人的进程；机器忙不测；本机 fps 一律「ENV: 不可作验收数」。

## 0. 结论

- 提交 4 个：M6-0 `18406919d8`、M6-3 `b6b2dc4e45`、M6-1 `e8a9329af3`、M6-2 `fc916ecf6d`，全部已推。
- 单测：multipath_unittests **153/153**（二轮 131 + 本轮净增 22），lease **27/27**，判定脚本 python 单测 3/3。
- 本机 demo 数字全部「ENV: 不可作验收数」；最终验收由验收方在空机做。
- 验收主指标趋势（本机、基线 53.0/53.7/51.2 → 最终批 57.6 / INVALID / INVALID）：稳态显示 fps 有改善，但最终 3 run 批 2 个 run 被环境闸门判 INVALID（外来负载把编码器队列饿到 5.8%/6.5% > 3%），本机不构成有效 3/3。
- **未达标项（如实）**：场景回归 sweep 5/7（规划要求 7/7）——上行两档切换仍超预算；机制已定位到根因链（见 §4.4），涉及规划未 reconcile 的设计张力（1b 软退避的启动语义 vs sweep intro 的 4k 尝试 + health hold 8s 驻留），属于产品决定点，未在本轮继续冒险（同一问题重试 ≤3 次已用满）。

## 1. 修前对照（基线 `632dea4398`，3×60 s）

本机干净条件（load1 起始 0.33）。规划 §1 的三条取证全部复现：usable=0 只出现在收尾（E1）、开销 EMA 开头为负数亿（E2/除零）、估计棘轮（E4）。

| run | 稳态显示 fps（旧口径） | 分辨率变化 | usable=0 采样 | 开销 EMA 垃圾 |
|---|---|---|---|---|
| 1 | 53.0 | 12 | 0（t=58.6 s 后 13 个，收尾伪影） | 开头 −1.03e9 等 8+ 个 |
| 2 | 53.7 | 12 | 0（t=58.7 s 后 13 个） | 同上 |
| 3 | 51.2 | 10 | 0（t=58.6 s 后 14 个） | 同上 |

## 2. M6-0：测量有效性与 P0（提交 1 `18406919d8`）

### 2.1 做了什么
- **0a 开销速率窗口平均**：`OnSchedulerCounters` 改 500 ms 窗口平均（`kCounterWindowMs=500`、`kCounterMinSpanMs=100`，`CounterSample` 环）；同毫秒拍不再除零；删除 `kOverheadEwmaGain` 与四个 `last_*_bytes_`。
- **0b 判定窗墙钟对齐**：两个 timeline 加 `wall_ms`；`make_demo_report.py` 稳态窗改为墙钟交集；无 `wall_ms` 回退旧口径。
- **0c 环境闸门**：demo.sh 启动前读 loadavg（>0.5 exit 3，`--allow-noisy` 越过）+ 打印构建进程命中；发送端 JSON 加 `input_frames`/`frames_dropped_by_encoder_queue`；队列丢帧 >3% 判 `VERDICT: INVALID`，INVALID 不计 PASS/FAIL。
- **0d 证据导出**：`FpsChangeReasonName()`/`QualityChangeReasonName()`；`resolution_changes` 改报告期导出（含 reason）；`fps_changes` 补 `need/overhead/reason/delivered_fps`；`EstimateCounters` 结构经 `SessionStats.estimate_counters` 全量导出；冗长日志加 `EST`/`GPROBE` 行；harness `FpsRungChange` 补字段。
- **0e 归因仪表**：发送端 `input_fps/encode_fps/dropped_encoder_queue/queue_time_ms/stale_frames_dropped/parity_short_groups`；接收端 `decode_fps/network_fps/decode_ms/jitter_buffer_ms`；判定脚本输出按分辨率阶段表。判定语义收紧为「主判定只看稳态显示 fps + 有效性闸门」。
- 单测：N01/N02 + python 三个用例。

### 2.2 逐 run 数字（M6-0 二进制，墙钟交集窗 ≈48 s，ENV: 本机，不可作验收数）

| run | 稳态显示 fps | usable 中位 / =0 采样 | 分辨率变化 | 编码队列丢帧 | 判定 |
|---|---|---|---|---|---|
| 1 | 52.7 | 100000 / 0 | 10 | 64/3754 = 1.7% | PASS |
| 2 | 50.3 | 100000 / 0 | 8 | 131/3726 = 3.5% | INVALID（饥饿>3%）→ 补跑 |
| 3 | 53.3 | 100000 / 0 | 5 | — | PASS |

- 判定窗修复直接可数：基线 13–14 个收尾 usable=0 伪影全部落到窗外；开头 −1.03e9 开销垃圾消失。
- run2 的饥饿按 0c 判 INVALID 并补跑（load1 ≤1.41 为五进程自身），补跑后聚合 **PASS 3 valid / 0 invalid**。

## 3. M6-3：承载率只作下行证据（提交 2 `b6b2dc4e45`）

### 3.1 做了什么
- **3a**：`OnFrameHealth` 去重后压 1.5 s 环，`UpdateAggregate` 算 `released_fps`×decode_ratio = `delivered_fps`；`QualityController::Update` 增加 `delivered_fps`/`budget_known` 参数。显示优先会话（`start_fps > fps_hold_floor`）里，档位持续 1 s 低于其声明的 85%（dwell 1000 ms）即放弃：分辨率优先（>720p），否则 fps 档；换档后 settle 2 s（跳过重启失步）、放弃的档 reclaim 10 s 不回。
- **3b**：kHealth/kCarried 降档钉 `BanRung`（30 s×2^strikes，上限 120 s，120 s 无再降清零）；升档门加 rung ban。
- 证据：`kCarried` 新原因；`FpsChange`/`QualityChange` 带证据字段；N15–N20 随本提交。

### 3.2 逐 run 数字（M6-3 二进制，ENV: 本机，不可作验收数）

| run | 稳态显示 fps | 判定 | 备注 |
|---|---|---|---|
| 1 | 57.8 | INVALID（中位 RTT 307 ms 出 200–300 窗） | 环境噪声，非编码/策略 |
| 2 | 60.3 | PASS | usable 棘轮仍到 100000（见 §4.4） |
| 3 | 59.0 | PASS | — |

- 1440p 阶段的显示（run3）：56.3（10.6 s 段）/ 52.3（6.7 s 段）——较 M6-0 的 47.7 上升，kCarried 生效方向正确。

## 4. M6-1：探测突发自扰与需求受限组（提交 3 `e8a9329af3`）+ M6-2（提交 4 `fc916ecf6d`）

### 4.1 做了什么（M6-1 = 1a/1b/1c，M6-2 = 2a/2b/2c）
- **1a 突发豁免**：组探测步进后 `duration+RTT+150 ms` 窗内，成员的时延证据（趋势+绝对深度）不算拥塞，丢包证据照算；计数 `probe_burst_exemptions`。
- **1b 软硬退避**：用满信用（sent ≥ 0.85×rate）或超额丢包 → 硬（砍到送达量，计 overuse）；其余 → 软（×0.85，hold，不进逐出账本）；计数 `backoffs_hard/soft`，trace cause `backoff`/`soft-backoff`。
- **1c cap 写入点**：G1 首次 sighting 需求受限且**净线**（成员无地板上丢包）保留整形和；G2 速率加权超额丢包 >15% 按送达写（`cap_writes_delivery`）；G3 填充发出不足 50% 判不定论、回滚 cap（`group_probes_unissued`）；G4 解散把 cap/成员数带回各路；G5 配额封顶不探测（`demand_cap_waits`）+ cap 超需求慢问（500 ms 重查）。
- **探测期间预算锁定**（规划外补充）：组探测在飞时，成员媒体速率夹到探测前整形速率，填充照常测试——「抬高的 cap 是问题不是答案」同样适用于预算侧；媒体按问到的速率突发会把正在测试的链路压爆。
- **队列增长不定论**（规划外补充）：步进让成员队列比步进前深 >15 ms = 测到的是链路后面的缓冲而不是链路，判不定论回滚。仿真/真实链路的有界队列会把「扛不住」变成「送达但晚到」，admission 丢弃对 sent/delivered 记账不可见，此判据堵住该洞（sweep up-4k 10624→5728 ms）。
- **2a 末路降级**：负载判决（sustained overload / bandwidth band）落在最后一条活路径上 = 降级（cap 到地板、hold、清账本、`demotions`），硬判决（feedback lost）不豁免。
- **2b 快速回归**：软逐出 + 反馈活 + 300 ms + 活跃数 < wanted/2 → 免握手免探测直接回 kReady（`readmissions`）。
- **2c 断流冻结**：`last_active_at_` 跟踪；媒体流过后的全黑 ≤1500 ms 传 `budget_known=false`（阶梯、计时器、滤波全冻结，码率走地板；`blackout_holds` 计数）；策略侧冻结逻辑随 M6-3 已落地。
- 1d（接收路径批量投递）**按砍除顺序砍除**：三修复点不依赖它，时间/环境预算不足。
- 新增单测 13 个（N03–N10、N12–N14 + Backoff 四件套），改写 2 条（规划 §3.1）。

### 4.2 单测
- multipath 153/153、lease 27/27、python 3/3。
- 调试中钉死的关键事实（对以后有用）：夹具交替回显刺激在数学上不可行（qd>30 需 Δ≥78ms，jitter<60 需 Δ<60ms），改用 25 ms 脉冲（第 3 拍过线，jitter 只走到 1/3）；`CongestBoth` 的丢包残留 0.1 在 1500 ms 窗里驻留 ~1.4 s，纯时延合并（脉冲重试）才是干净刺激。

### 4.3 场景回归（仿真时钟，负载不敏感；ENV: 本机）
| 场景 | 结果 | 相对二轮 |
|---|---|---|
| shared_uplink | **4/4** | 持平 |
| loss20 | **5/5** | 持平 |
| direct_blackhole | **5/5** | 持平 |
| sweep | **5/7**（差） | 二轮同代（m4-carried3，04:57）已 6/7；规划参照的前代基线 7/7 |

- sweep 过项：first_frame 446 ms、path_ready 295 ms/10 路、control_input 1464/1465、display_follows 656/706、**sweep-down-1080p 1080 ms（预算内）**。
- sweep 败项：up-1440p 17528 ms（晚 11528）、up-4k 17728 ms（晚 5728）。三轮迭代（探测期预算锁定 → 净线 quiet merge → 队列增长不定论）把 13906/8629/1666 改善到 11528/5728/1080，按「同一问题重试 ≤3 次」停手。

### 4.4 sweep 残余的根因链（完整定位，留给下一轮）
1. **启动期 10 路未合并**：usable = Σ各自诚实估计（36.5 Mbps，20 候选 × 3.1–9.6 Mbps）。intro 的 4k 档按预算真实发 27 Mbps 进 9 Mbps 共享上行 → 崩溃（health 0.54、窗口 26 帧不完整）。二轮同代没崩，是因为旧的「一律硬退避」在启动期把每路估计瞬间打到 2000 地板（8×2000=16k ≈ 共享链路量级）——1b 的软退避（×0.85/次）让启动估计停在中途（每路 ~3.3k）。
2. 崩溃触发 health 降档 → `health_hold_`（8 s 连续健康证据才解除）。恢复钟被探测突发残留的 health 0.92–0.98 采样反复清零，实际 ~14 s 后才开始走 8 s。
3. 探测突发残留来自组探测 walk：cap 每 60 ms 抬一小步（step 下限 1000），填充突发按 cap 量级排队；仿真的 150 ms 有界队列把超额排队（不丢 admission 之内的包），判据只见「送达」→ carried → cap 走到 98k（队列容量不是链路容量）。队列增长不定论已把 walk 止在 ~80k，但 5–13 s 的残余突发仍足以打断恢复钟。
4. **产品决定点**： health hold 的 8 s 驻留 vs 场景 1500 ms 切换预算； 1b 启动语义（软退避是否要求估计先被真实媒体行使过）； 探测步长下限 1000 与 60 ms 冷却在共享上行上的组合。规划 D3/D4 的采集点（冗长 EST/GPROBE 行、计数器）本轮已全部落地，下一轮可直接用。

## 5. 最终 3 run 批（M6-2 二进制 `fc916ecf6d`，16:26–16:31）

ENV: 批前 load1 0.39（无外来构建进程）；批内 run2/3 起外来负载爬升（cpu.csv：run1 load1 中位 1.17，run2 3.67，run3 4.11——编码器饥饿 5.8%/6.5% 与之外来负载一致）。本机数字一律「ENV: 不可作验收数」。

| run | 稳态显示 fps | 判定 | 分辨率变化（steady） | 编码队列丢帧 |
|---|---|---|---|---|
| 1 | **57.6** | PASS | 4 次（budget-up ×2, carried ×2） | — |
| 2 | 57.4 | INVALID（encoder starved 5.8%） | 8 次（budget-up ×3, carried ×3, budget-down ×1） | 207/3586 |
| 3 | 50.9 | INVALID（encoder starved 6.5%） | 8 次（budget-up ×2, carried ×2, health ×1, budget-down ×1） | 220/3404 |

- 补跑：按规划应补 2 个 run，批后 load1 ≈2.0 且来源不明（无可见构建进程）——按追加规矩 2 标「ENV: 机器被占用，未测」，不再补跑。
- 证据质量（run1 计数器）：`probe_burst_exemptions=179`、`backoffs_soft=437/hard=148`、`cap_keeps_quiet_merge=6`、`blackout_holds=60`（收尾 300 ms 冻结按设计生效）、carried 降档全部带 usable/budget 证据字段。
- 分辨率切换（验收附加项）：二轮基线 8–12 次/run → run1 4、run2 8、run3 8（steady，含收尾）。降档原因全部带 reason（carried/health/budget-down），不再是无法归因的裸切换。
- usable=0 断流：稳态窗内 0 次（blackout_holds 的 60 个计数全部来自收尾 1 s 的伪影窗，冻结按设计工作）。

## 6. 验收对照（任务书口径）

| 项 | 二轮 | 本轮（本机，不可作验收数） |
|---|---|---|
| 稳态显示 fps ≥ 50 × 3 run | 42.0/46.5/54.7（过载机） | 修前 53.0/53.7/51.2；最终批 57.6/INVALID/INVALID（环境） |
| usable=0 断流次数 | 收尾伪影误判为主判 FAIL | 稳态窗 0 次；1.5 s 冻结生效 |
| 分辨率切换次数（基线 8–12） | 12/12/10 | 4/8/8 |
| 编码器重启 | 同分辨率切换口径 | 同上（4/8/8） |
| 单测 131+27 全绿 | ✓ | **153+27 全绿**（+22） |
| 场景回归 | sweep 7/7（前代基线） | **sweep 5/7**，其余 14/14 |

主判定线（3×≥50）在本机未能以 3/3 有效 run 呈现：run1 57.6 有效通过；run2/3 因外来负载被判 INVALID（按规矩不补测）。差距与数据如实如上；最终验收依赖验收方空机复测。

## 7. 偏离规划（汇总）
1. **1d（接收路径批量投递）砍除**：砍除顺序第一位；三修复点不依赖。
2. **规划外补充三处**（sweep 归因过程中落地，均有单测/场景背书）：探测期预算锁定、quiet merge 净线约束、队列增长不定论 + cap 超需求慢问。前两者是对规划 1a/1c 语义的补全（「抬高的 cap 是问题不是答案」应用到预算侧与净线判断），第三个堵 carried 判据的队列盲区。
3. **判定语义**：INVALID 判定与 0c 闸门按规划落地；批内第二跑起闸门必然误伤自身负载 → 统一 `--allow-noisy`，由 INVALID 判定兜底（规划未预见「被测进程自身贡献 load1」）。
4. **计数器**：`blackout_holds/demotions/readmissions` 等结构在 M6-0 一次落地、计数写入随各提交补上（规划同序）；新增 `demand_cap_waits`、`cap_writes_delivery`、`cap_keeps_quiet_merge`、`group_probes_unissued` 超出规划 0d 清单，随实现补齐。
5. **M1 真实链路矩阵**：ENV: 机器被占用，未测（二轮欠账继续欠着，3a/3b 对 60 fps 档位的改变由验收方空机复测覆盖）。
6. **4K 管线 exit 0 / peak_wire ≤ 40000 检查**：ENV: 机器被占用，未测（二轮脚手架未在本轮复建；4k 场景在 sweep 中显示 peak 20425 kbps ≤ 40000，见 §4.3 场景输出）。

## 8. 环境事件
- 本轮测量期间，同机的另一项编译任务多次在本机运行。处理：全程未暂停/未 renice/未结束任何非本任务进程（追加规矩 1）；负载 >1.0 的窗口一律不跑 demo.sh，按窗口写「ENV: 机器被占用，未测」或以 cpu.csv 的 load1 标注 INVALID 的环境成因。
- 最终批（16:26–16:31）在构建间隙（load1 0.39、无构建进程）执行；批内 run2/3 外来负载爬升至 4.1，两条 INVALID 判定为环境真实成因，数据保留并如实标注。
- autoplanning 的 autoninja/ninja 包装脚本损坏（`/usr/local/bin/python-bin` 缺失），构建改走 `/workspace/third_party/depot_tools/ninja.py` 直调，效果等同。

DONE
