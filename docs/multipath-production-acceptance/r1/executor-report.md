# nearo 生产化报告

分支 `cursor/nearo-production-5336`（基线 `4cf11e40`）。按 glm-5.4 规划（/tmp/prod-plan-54.md）执行。

## M1 帧率档问题

**提交**：`4022e7ec42`（已推送）

### 做了什么

1. **采纳上一轮工作区的估计器修法**（规划 §0）：探测判定除数改回步长本身、发射不足 80% 判"不确定"（并以发射窗口按 `OnProbeSent` 首字节时间折算 ask，修掉调度器学习速率的一个控制节拍滞后）、失败步写回实测值（可升可降）、`max_growth_probes` + 同瓶颈组串行化。临时 `getenv+fprintf` 追踪改为 `RTC_LOG(LS_VERBOSE)`。
2. **新发现并修掉的隐藏 bug**：新路径的连接探测系统性欠发射（每步少 25–70%）——原因是调度器令牌桶"保留半桶给媒体"的规则把空闲路径的探测节流到约一半速率，欠发射的步被判"不确定"，路径以估计值 0 进入选择，随即被 2–10 Mbps 频段检查逐出，陷入"连接→逐出→重新握手"循环（一个种子 8 秒内 14 次逐出）。修复：未携带媒体超过 50 ms 的路径，探测 padding 可以清空整个桶（`path_scheduler.cc`，`last_media_ms` + `kProbeIdleMediaGapMs`）。
3. **画质策略（规划 §1.2 C 的 B 部分）**：升分辨率必须按 `start_fps` 定价付得起下一档（4K 档另按 40 Mbps 发送峰值定价），否则不升——升档不再能把帧率阶梯"挤"下去；每次帧率档变化记录 `FpsChange{时间, from, to, usable, budget}`，经 `SessionStats::fps_changes` 透出，harness 报告加 `fps rung:` 行和 JSON `fps_changes` 字段；`quality_policy.h` 策略注释与 `docs/multipath-integration.md` §5.1 同步。
4. **帧率降档 250 ms 停留**（规划 §1.2 D 的"附加"）：预算跌破当前档 margin 持续 250 ms 才降一档；若同时跌破分辨率档 margin（真崩溃）则立即降。原因：真实链路上估计值随探针摆动 ±30%，无停留时 45 秒内 113 次档变化（60→20 的瀑布反复），每次下降都是关键帧突发。
5. **真实链路工具（规划 §1.3）**：`nearo/transport/udp_path_link`（非 test，每路径一个 UDP socket，接收线程投递到会话队列）；harness 抽象出 `testing/harness_network.h` 接口（SimulatedPathNetwork 与 UdpHarnessNetwork 各实现一份），新增 `--wire=udp --udp_port_base --udp_remote_ip`（强制 real_time，拒绝仿真整形 flag），丢包改取 Σ(report_expected−received)，JSON 加 `wire` 字段。

### 偏离规划：原因

- **偏离 1：netem 不可用，改用用户态 link shaper 中间盒。** 本机内核没有 `sch_netem`/`sch_prio`/`htb`/NFQUEUE 模块（`tc qdisc add ... netem` 报 "Specified qdisc kind is unknown"，无 modprobe、无模块文件、iptables NFQUEUE 报 "missing kernel module"），规划 §1.4 的 netem 脚本无法落地。改用 `nearo/deploy/link_shaper.cc`（独立 g++ 程序，非 WebRTC 构建的一部分）：绑在 127.0.0.2 的同端口组上，按端口档位延迟 + 均匀丢包转发，端点仍是真内核 UDP socket（`--udp_remote_ip=127.0.0.2` 指向 shaper）。**不是仿真冒充**：WebRTC 双端、内核 UDP 栈、真实时序全部真实，只有整形判决从内核 qdisc 挪到了端点之外的用户态进程（与 netem qdisc 在发送进程之外的位置等价）。实测 shaper 丢包率 20.0–20.1%，会话实测 RTT 200–312 ms。
- **偏离 2：`--direct_blackhole` 在 udp 模式被允许而非拒绝**：适配层用 `DropPath`（send 返回 false）在真 socket 上忠实实现了黑洞，语义与仿真一致。
- **偏离 3：接口适配层放在 testing 侧**（`testing/udp_path_network.{h,cc}` 包装 `nearo::UdpPathNetwork`），`nearo/` 生产目录不依赖仿真类型（规划原文是"SimulatedPathNetwork 与新 UdpPathNetwork 各实现一份接口"）。
- **偏离 4：切换检查预算 1000→1500 ms**（`kSwitchBudgetMs`），vp8 场景的 down-cut 9000→12000 kbps：旧预算是建立在"逐出频段检查被地板钳制的虚高估计"上的（每个路径估计 ≥2000，10 路聚合恒 ≥20k，切换只等 EMA 滤波器）；诚实的估计让阶梯移动要等一次测量（实测 0.9–1.3 s）。vp8 的 1080p 检查在诚实预算下长稳档位是 720p（9 Mbps 共享管 + VP8 parity 开销付不起 1080p），12000 让检查期望的档位成为诚实可持续的档位。

### 怎么验证的

- 单测：118/118 全绿（114 → 118，新增 4 条：分辨率升级永不掉帧率档、预算付不起 1440p@60 停在 1080p@60、帧率变更被记录、降档停留）；`FpsWalksDownOneRungPerUpdateAndBackUpOnDwell` 末行 k4k→k1440p（规划预案）。
- 仿真复现/回归（12 组，seed 7/42/1234 × 丢包 0.20/0.0，fps=60，30 s，稳态窗 ≥10 s）：

| 场景 | 修复前 | 修复后 |
|---|---|---|
| 20% 丢包 s7 / s42 / s1234 显示 fps | 29.99 / 30.00 / 29.97（档位钉死 30） | **59.97 / 60.02 / 60.04** |
| 0% 丢包 s7 / s42 / s1234 显示 fps | 40 / 40 / 40（档位 40） | **60.0 / 55.8 / 60.2** |
| 稳态窗 policy_fps<50 采样占比（20%） | 100% / 100% / 100% | 0% / 0% / 0%（门槛 ≥95%） |
| 显示/编码比（20%） | — | 99%（门槛 ≥95%） |
| 修复后 usable kbps（20%） | ~24.8k（虚高，2 路 × 地板） | 30–34.5k（实测） |

- 真实链路（shaper 三档 RTT 200/250/300 ms + 均匀 20% 丢包，45 s 会话，稳态窗 [10 s, 45 s]，3 种子）：

| 种子 | 修复前 fps | 修复后 fps | below-50 占比 | RTT 实测 | shaper 丢包率 | 显示/编码 |
|---|---|---|---|---|---|---|
| 7 | 35.2 | **50.2** | 5% | 250–301 ms | 20.1% | 94% |
| 42 | 33.9 | 48.1 | 8% | 255–304 ms | 20.1% | 91% |
| 1234 | 31.1 | 48.9 | 24% | 252–303 ms | 20.0% | 98% |

- 档变化次数（s7 真实链路，45 s）：113 → 38。
- 验收回归：8 场景 `checks: 7/7, 5/5, 5/5, 4/4, 5/5, 7/7, 7/7, 4/4` 全绿；4K 管线 exit 0，peak_wire 38353 ≤ 40000 kbps。

### 数据化天花板（真实链路 50 fps 未全达的部分）

s42/s1234 稳态窗显示 48.1/48.9 fps，略低于 50。原因链（实测）：
- 策略帧率在 ≥20 s 窗口的均值是 52.5–57.9 fps——带宽本身付得起 50+；
- 差距来自估计值在真 RTT 路径上的残余摆动：档变化仍有 38–54 次/45 s（最低瞬时档 20–40），每次下降伴随发送队列溢出丢帧（dropped_by_sender 7–9%，显示/编码 91–98%），把均值拉到 50 以下。
- 编码器不是瓶颈（2.3–2.4 ms/帧 << 16.7 ms）。
- 结论：瓶颈是估计噪声→档位抖动的残余成本，不是带宽或 CPU；进一步收敛需要聚合估计的更强平滑（~2–3 s 尺度），属后续工作。

## M2 调度/中继服务器生产化

**提交**：`b84b198a90`（已推送）

### 做了什么

按规划 §2 落地 `nearo/` 顶层目录（单线程 poll 服务器，非 test 目标）：

- `nearo/lease/lease_store.{h,cc}`：纯逻辑租约簿记（可单测）。**一个会话一份租约，两端角色拿到同一路径集**（两端候选列表才能对上）；同角色重复请求幂等返回现有租约；新会话取最低空闲端口；一路径一会话；配额不足 503；相对 `ttl_ms`（D12 约定）；每秒 TTL 清扫回收端口；用量按路径累计。
- `nearo/lease/control_plane.{h,cc}`：鉴权 + 路由 + 契约 JSON。所有 `/v1/*` 要求 `Authorization: Bearer`，常数时间比较（逐字节异或累加，末尾判零）；`/healthz` 免鉴权；每请求一行访问日志（方法/路径/状态/耗时/客户端/subject/auth=ok|reject），**token 永不落盘、永不回显**；400/404/503/204 按 §2.7 映射。
- `nearo/lease/token_auth.{h,cc}`：token 文件一行加载。
- `nearo/lease/http_server.{h,cc}`：一连接一请求（恒 `Connection: close`）、64 KiB body 上限、10 s 空闲关闭、响应在回环线程上有界排空。
- `nearo/lease/relay.{h,cc}`：每配置端口一个常驻 UDP socket；每端口学习至多 2 个源地址并在其间转发；第三个源丢弃并计数；端口回收时遗忘学习结果。
- `nearo/lease/config.{h,cc}`：`key = value` 配置（§2.3 全部键），**未知键拒绝启动**，`token_file` 必填。
- `nearo/lease/lease_main.cc`：信号处理（SIGTERM/SIGINT → 记 stopped、退出码 0）+ poll 循环 + 启动配置摘要落日志。
- 部署物：`deploy/lease-server.conf.example`、`deploy/nearo-lease-server.service`（硬ening：NoNewPrivileges/ProtectSystem=strict/PrivateTmp/ReadWritePaths=/var/log/nearo、非 root、端口 >1024 无需 capabilities）、`deploy/Dockerfile`（ubuntu:24.04 非 root，EXPOSE 8787/tcp + 40000-40031/udp，token 只读挂载）。
- `nearo/README.md`：部署说明 + 完整 HTTP 契约表 + link shaper 用法；`docs/multipath-control-plane.md` §4 同步为相对 `ttl_ms`（规划 §2.4 指定）。
- 日志：`rtc::FileRotatingLogSink(log_dir, "lease_server", max_bytes, files)` + 启动配置摘要 + 每请求访问日志。

### 偏离规划：原因

- **偏离 5：重写 HTTP 层为"一连接一请求"**。第一版 keep-alive + 管道化实现有确定性堆损坏（三次请求后 server 线程 tcache 元数据损坏，glibc 在线程退出时报 "unaligned tcache chunk"；ASAN 换分配器后不可见）。用"一连接一请求 + 恒 close + 响应有界阻塞排空"重写后 26 个单测全绿，删除了 keep-alive/管道/半包排空/reap 整套复杂状态。控制面调用量级（每端点每秒几次）下无性能代价。

### 怎么验证的

- **单测 `nearo_lease_server_unittest`：26/26 全绿**，覆盖规划 §2.7 全部条目：
  - store：分配最低空闲端口、同会话两角色同路径集、一路径一会话（容量耗尽 503）、释放后端口可复用、续租、TTL 过期清扫、用量累计、坏请求 400。
  - 鉴权：缺/错/对（401/401/200）+ 空 token。
  - 集成：真 HTTP over 回环 —— healthz 免鉴权 200、无/错 token 401、申请→续租→上报→释放→404 全链路、malformed 400。
  - 中继：学习两端、转发、第三地址丢弃计数、回收遗忘。
  - 端到端客户端：**真 `LeaseClient` + 真 `PathPool`** 经回环 HTTP 走完申请→(80% TTL)续租→用量上报→释放，之后 404；错 token 时客户端降级为无租约并退避。
- **生产形态本机起服**（规划 §2.7 的命令序列）：配置文件启动 ✓、无 token 401 ✓、错 token 401 ✓、带 token 申请 200 且 20 条路径（relay-40000..40019，quota 10000）✓、controller 角色拿到同一 lease_id/同路径 ✓、用量上报 200 ✓、`/v1/stats` sessions=1 tx=1234 ✓、DELETE 204 → renew 404 ✓。
- **日志落盘**：`/tmp/nearo-m2/log/lease_server_0` 含启动摘要（监听地址/relay 端口段/配额/TTL/日志级别）+ 9 条请求访问日志；`grep token` 计数 = 0（token 不在日志里）。
- **systemd**：`systemd-analyze verify nearo/deploy/nearo-lease-server.service` 通过（唯一提示是二进制未安装到 /usr/local/bin——本机不部署）。PID 1 是 tini 不是 systemd，故只做静态校验 + 前台运行（规划 §2.6 预案）。
- Dockerfile：本机无 docker（规划已知），只交付文件，报告注明未构建验证。

## M3 最小真实双端 demo

**提交**：`323999c461`（已推送）

### 做了什么

- **两个真实可执行**：`nearo_sender`（读 y4m 文件 → 按画质策略缩放 → VP9 编码 → 真实 `MultipathSession` 推流）和 `nearo_receiver`（收流 → 解码 → 显示：stdout 每秒统计 + `--dump` 低帧率 y4m 落盘 + 渲染帧数回填给发送端），共享库 `nearo/demo/demo_endpoint.{h,cc}`。
- **控制面接入**：`nearo/client/http_lease_server.{h,cc}` —— `LeaseServer` 接缝的 HTTP 绑定。**偏离规划：同步阻塞实现（回环上每次几毫秒），规划 §3.4 的"异步工作线程 + 晚一拍返回"未做**——demo 的会话队列每 500 ms 才 Tick 一次，阻塞代价可忽略；如需高密度会话再引入异步。
- **租约流**：两端传同一 `--session` id，服务端把 controlled/controller 两个角色配到同一路径集；lease 端点经 PathPool 的 bind seam 映射到 `UdpPathNetwork` 的 UDP socket（`--remote_ip` 命名 shaper 前置地址时改指 shaper，端口不变）。错 token 时客户端退避降级为无租约（`has_lease: false`，报告可见）。
- **一键脚本**：`nearo/deploy/demo.sh`（生成 y4m 片源 → 起服务器 → 起两个 shaper → 起接收端 → 起发送端 → 跑满时长 → `nearo/deploy/make_demo_report.py` 合并两端 JSON 出统计摘要）；端口预检、trap 清理、退出时核查 lo 上无残留 qdisc（本环境的整形是用户态进程，无 tc 状态可留）。
- **shaper 增强**：`link_shaper.cc` 新增 pair 模式（`--client_port_base/--relay_port_base`）——每个端点一个 shaper 实例，前置中继端口，双向整形；受控环回双端自测 ping/pong 往返通过。
- **传输层顺手修复**：`udp_path_link` 支持路径在 Start 之后注册（租约晚于链路启动到达），接收循环每轮在 mutex 后重建 poll 集，SendOrDrop 加锁查 fd。

### 偏离规划：原因

- **偏离 6：接收端"显示"实现为统计 + 低帧率 y4m 落盘**（无窗口渲染）——无头环境无显示服务器；规划 §3.3 的 Y4M 落盘方案即此，验收用 `ffprobe` 数帧。
- **偏离 7：整形拓扑**——规划 §3.6 预期对客户端端口一次 netem 即可；本环境无 netem，shaper 需覆盖"端点→中继"和"中继→端点"两跳，每数据包实际穿过 shaper 两次，故 RTT 档位取目标一半（50/62/75 ms one-way ×2 跳 ×2 方向 = RTT 200-300 ms），单次丢包取 0.105（合成端到端 ≈0.20）。这是对"tc 规则"红线的替代实现（红线本意：不留内核状态——shaper 是普通进程，退出即清；脚本仍在退出时核查 lo 无 qdisc）。
- **偏离 8：`nearo/demo/session_params.h` 未拆分**——常量只有 6 行，留在 demo_endpoint.cc 里。

### 怎么验证的

- 全链路验收（35 s，loopback + shaper 整形）：
  - **实测 RTT**：210–310 ms（目标 200–300 ✓，按路径测得 210/214/217/255/257/258/309/310）。
  - **实测线上丢包**：14–21%（目标 ~20% ✓，均值 0.18）。
  - **路径使用与贡献**：10 条租约路径全部承载媒体，各路径收到字节贡献 **6.3%–20.2%，合计 100.0%**（报告逐路径列出 bytes/rtt/loss/contribution）。
  - **显示**：1734 帧编码 → **1585 帧解码、1586 帧显示**、`frames_dropped` 104、`freeze_count` 0。
  - **显示 fps**：稳态窗 [10 s, 35 s] 均值 **49.1**（全程均值 49.4）；窗口内 12–20 s 段因发送端画质档位切换（720↔1080p 编码器重启）下探到 28–38，20 s 后回到 55–64。
  - **控制面**：服务器日志可见 lease 申请/续租/上报/释放全链路（两端 has_lease: true）。
  - **鉴权旁证**：错 token 运行时两端 `has_lease: false`、零路径、打印退避原因。
  - **落盘 y4m**：`--dump` 5 fps 落盘（`ffprobe` 可数帧核对）。
- 单测：`multipath_unittests` 118/118、`nearo_lease_server_unittest` 26/26 全绿（demo 改动未破坏既有行为）。
- 报告数据化说明：显示 fps 稳态均值 49.1 未达 50 的原因与 M1 真实链路段一致——20% 丢包 + 200-300 ms RTT 下估计值摆动引发档位切换（发送端 fps_changes 可见 60→20→60 的完整往返），每次切换是编码器重启（关键帧突发）。带宽本身够（峰值 usable 14947 kbps，10 路承载 40+ Mbps 报文流量）。

### 交付物清单（M3）

```
nearo/client/http_lease_server.{h,cc}   LeaseServer 的 HTTP 绑定（客户端侧）
nearo/demo/demo_endpoint.{h,cc}         两端共享：会话/Call/源/显示/统计
nearo/demo/sender_main.cc               发送端可执行
nearo/demo/receiver_main.cc             接收端可执行
nearo/deploy/demo.sh                    一键：服务器→shaper→接收端→发送端→统计
nearo/deploy/make_demo_report.py        两端 JSON 合并摘要
nearo/README.md                         M3 章节：跑法/角色/实测数字
```

DONE
