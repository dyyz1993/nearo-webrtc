# Nearo multipath control plane — implementation plan

Status: steps 1-7 implemented (2026-12-22, branch `cursor/nearo-multipath-report-5336`)
Date: 2026-12-22
Design reviewed: `docs/multipath-control-plane.md` (design doc, Chinese)
Code reviewed for this plan:

- `modules/multipath/path_controller.{h,cc}` (control plane: probing, selection,
  rate control, bottleneck groups, quality)
- `modules/multipath/path_scheduler.{h,cc}` (send path: queue, per-path token
  buckets, erasure grouping, aggregate media cap)
- `modules/multipath/path_session.{h,cc}` (integration seam, wire stats)
- `modules/multipath/path_selector.cc`, `path_stability.cc`, `path_types.h`,
  `quality_policy.{h,cc}`, `multipath_protocol.h`
- `modules/multipath/BUILD.gn`, `simulated_pipeline.h`,
  `testing/simulated_path_network.{h,cc}`, `testing/multipath_e2e_harness.cc`
  (scenario list, session wiring), `multipath_unittest.cc` (existing fixtures)

The design doc is not modified; every issue below is listed here. Section 1 is
the review, section 2 the questions that genuinely block implementation,
section 3 the ordered work breakdown, section 4 the quota enforcement design
(the risky part), section 5 the test plan, section 6 the risks.

---

## 0. What landed (2026-12-22)

Steps 1-7 of section 3 are implemented; step 8's harness flags and quota-on
scenarios are not (the harness runs unchanged, with no lease configured).

- Steps 1-3 (quota plumbing, clamp, counters): `path_controller.{h,cc}`
  (`SetPathQuota`, `SetTotalQuotaKbps`, `RetirePath`, `RevivePath`,
  `StartPath`, clamp in `EffectiveRateKbps`, probe suppression, total quota
  on the drain), `path_session.{h,cc}` (`SetPathQuota`, `SetTotalQuotaKbps`,
  `RetirePath`), `path_scheduler.{h,cc}` (`quota_bound` on `SchedulerPath`,
  `quota_overage_bytes`, `quota_dropped_packets` - stale drops counted only
  while every rate bearing path is quota bound).
- Steps 4-5 (contract types, `LeaseServer` seam, fake, client):
  `lease_types.{h,cc}`, `lease_server.h`, `lease_client.{h,cc}`,
  `testing/fake_lease_server.{h,cc}` (target `multipath_test_fakes`).
  No JSON: the wire encoding is part of the out-of-module HTTP binding
  (locked decision 1), so validation is tested at the struct level.
- Step 6 (pool, retirement): `path_pool.{h,cc}` (`LeaseHandler` impl; the
  caller-provided `EndpointBinder` is the path-to-transport seam), new
  `PathPhase::kRetired`.
- Step 7 (usage): `usage_tracker.{h,cc}`, `MultipathSession::CollectUsage`
  (outbound loss from the received report counters, this-window eviction
  deltas), `EvictionCauseFromString`.
- The lease client is passive: the caller drives `Tick(now)` and decides
  the threading; the pool applies through the session's `PathPool::Sink`
  methods, which run on the session queue.

Tests: `multipath_unittest.cc` grew the quota/probe/lease/pool/usage suites
(36 new tests; the whole binary is 105 green). The 8 acceptance scenarios
at seed 7 pass unchanged with no lease configured.

---

## 1. Design review

Verdict up front: the architecture (server does coarse selection + quota,
client keeps its existing local probing/selection) is sound and fits the
existing code well. The problems are concentrated in *where* the quota is
enforced, an internal contradiction about probing, a wrong field in the usage
report, and the absence of any transport/link-creation story for leased
paths. Roughly half of section 7's file table points at the wrong place.

### 1.1 Incorrect assumptions about the existing code

**D1 — Quota enforcement is placed where no send path exists.** The design's
change table says `path_controller.cc`: "发包前检查配额；超过则丢弃并计数"
(check quota before sending; drop and count the excess). The controller has
no pre-send hook and never sees packets before they leave. The send path is:

```
Call → MultipathSession::SendRtp        path_session.cc:107
     → PathScheduler::EnqueueRtp        path_scheduler.cc:185  (queue + RS grouping)
     → PathScheduler::Pump              path_scheduler.cc:476
     → PickSlot / Emit                  path_scheduler.cc:364 / 418
     → callbacks_.send = SendOnPath     path_session.cc:264
     → link_->SendDatagram              path_session.cc:277
```

The controller is informed only *after* the fact (`OnSent`,
`OnProbeSent`, path_controller.cc:484-506). A per-send drop-and-count can
only be implemented in `PathScheduler` — which the design's file table does
not list as changing at all. As written, the design's central mechanism
("超出的部分在客户端就丢弃") has no home.

**D2 — The hard cap already exists as shaping; "drop the excess" is
unnecessary and harmful.** `PathScheduler` shapes every path with a token
bucket: `PathSlot::credits` refilled at `rate_kbps` (`Refill`,
path_scheduler.cc:340-352), a bucket of `max(2600 B, rate × 1.25 B)`
(path_scheduler.cc:84-88, `bucket_ms = 10`), and a credit check in
`PickSlot` (path_scheduler.cc:375; a full-bucket path may take one larger
packet and go into debt). The shaping rate is the controller's per-path
`rate_kbps`, written in `UpdateAggregate` (path_controller.cc:1563) from
`EffectiveRateKbps` (path_controller.cc:1587) and published via
`SchedulerPaths` (path_controller.cc:1668) into `scheduler_.SetPaths`
(path_session.cc:765). Clamping that one number to the quota **is** the hard
cap; nothing needs to be dropped. Dropping queued non-stale packets to
enforce a quota would be strictly worse than shaping: a dropped packet
guarantees an unrepaired frame (PLI, dependency cascade), while shaping only
adds ≤ `bucket_ms` of delay and lets the existing aging valve
(`DropStaleHead` + `frame_max_age_ms = 150`, path_scheduler.cc:113, 400-416)
and the encoder pushback (path_session.cc:829-834) shed load gracefully.
Additionally, dropping media after `AddMediaPacket` (path_scheduler.cc:227)
has already accounted it into a Reed-Solomon group would produce parity
groups protecting packets that never went out, corrupting the receiver's
group accounting.

**D3 — The 80% soft limit double-discounts.** §5.2 says
`target = min(带宽估计, quota × 0.8)`. The quality policy *already* takes an
80% media share of usable bandwidth after overhead
(`kMediaBudgetPercent = 80`, quality_policy.cc:27, applied in
`MediaBudgetKbps`, quality_policy.cc:77-79). Applying another ×0.8 to quota
yields 64% utilization and re-introduces exactly the wire headroom the quota
exists to remove. The quota must enter as **usable bandwidth**
(`drain_kbps_`), not as a second discount on the encoder target.

**D4 — U2 (quota 0 path "仍可探测") contradicts §5.1 and the scheduler.**
A connect probe *is* sending: steps of 4000/10000 kbps
(`connect_probe_steps`, path_controller.h:86; `StartProbeStep`,
path_controller.cc:240-243). A literal reading of the hard cap ("发送速率
不得超过 quota") forbids probing a quota-0 path. Mechanically, the scheduler
also makes it impossible without a carve-out: probe padding is emitted only
for slots with `rate_kbps > 0` (path_scheduler.cc:559-563) and `PickSlot`
skips rate-0 paths (path_scheduler.cc:370). So U2 as written is not
implementable; §5.1 as written is not true. The design must state the
carve-out explicitly (see §4.3 below).

**D5 — The usage report mixes directions.** §4.4 reports per path
`tx_bytes`, `rx_bytes`, `lost_packets`, `expected_packets`. In the existing
code `tx_*` counts what *we* sent (path_session.cc:281-282) while
`lost_packets` / `expected_packets` are the receiver-side accounting of what
the **peer** sent to us: `wire.lost_packets = path.expected - path.received`
(path_session.cc:883-885), derived from inbound `path_seq` accounting
(multipath_protocol.h:104-117). Reporting that as "loss on the path I use"
tells the server the wrong thing — outbound loss per path is only known from
the reports we *receive* (`PathReportMessage.expected/received`, consumed in
`OnReport`, path_controller.cc:423-444). The report contract must define
directions explicitly or the server's health scoring will be built on
inbound loss that the reporting client does not control.

**D6 — `evicted_reason` enum does not exist in the code.** §4.4 offers
`null | rtt_diverged | loss_diverged | overuse`. Actual eviction reasons are
free-form strings: "feedback lost", "bandwidth left 2-10 Mbps", "jitter
above limit", "rtt diverged from stable set", "loss diverged from stable
set" (path_stability.cc:58-67), "sustained overload below 2 Mbps"
(path_controller.cc:949), "bandwidth left 2-10 Mbps" (path_controller.cc:1449).
Also `last_evict_reason` and `evictions` are cumulative counters
(path_controller.cc:692-695), so "reason" needs a *this-window* definition
(diff `evictions` between reports) or the server will re-count old evictions
every 10 s for the life of the session. A mapping table is needed (§3 step 7).

**D7 — There is no way to retire a path, and leased paths accumulate.**
`AddCandidate` DCHECKs uniqueness (path_controller.cc:119) and nothing ever
removes a path from `paths_`. Renewal can shrink or change the leased set;
losing a lease must stop use of its paths. Without a retirement mechanism,
retired paths keep handshaking forever (`kFailed` retries every
`failed_retry_ms = 150` ms, path_controller.h:63, path_controller.cc:732-740)
and every path ever added costs a linear scan per packet
(`Find`, path_controller.cc:99-106, called from `OnSent` per packet via
path_session.cc:286) — a 100-path pool over a long session grows both the
chatter and the per-packet cost without bound.

**D8 — `session_id` name collision.** The lease request's
`"session_id": "uuid"` collides with `MultipathSessionConfig::session_id`
(`uint32_t`, the wire frame discriminator, path_session.h:142,
multipath_protocol.h:59). Different concepts; the lease identity needs a
distinct name or the collision will land in the code.

**D9 — The endpoint field is unactionable: no link factory exists.**
`AddCandidatePath(path_id, is_direct)` (path_session.h:206) carries no
endpoint; the id → transport mapping is owned entirely by the `PathLink`
implementation (path_session.h:47-56; test impl
`SimulatedPathNetwork::AddPath`, simulated_path_network.h:117). Nothing in
`modules/multipath` can turn `"1.2.3.4:3478"` into a working link. The
design's `path_pool` ("按需注入候选") silently assumes a seam that does not
exist (see Q2).

**D10 — There is no HTTP client to build `lease_client` on.** §7 specifies
`lease_client.{h,cc}` as an "HTTP 客户端" inside `modules/multipath`. The
module has no socket/network dependency at all (BUILD.gn:38-60) and WebRTC's
module layer has no reusable HTTP client. As specified the file is not
buildable; it needs to be an abstract `LeaseServer` interface with the
HTTP/gRPC binding outside the module (see Q1).

### 1.2 Missing failure modes

**D11 — Lease change/restart reconciliation is undefined.** I3 (server
restart mid-call) implies a new `lease_id` and possibly a different path
set. What happens to active paths that are not in the new lease? Nothing in
the design defines the migration (keep-until-TTL? immediate retire? grace?).
Combined with D7 this is the most dangerous unspecified behavior, because
the naive implementations (yank the paths, or keep them forever) are both
wrong.

**D12 — Two conflicting TTL notions.** The lease has `expires_at_ms`
(server absolute clock) and each path has `ttl_ms`. §4.2 renews at 80% of
the lease time — of which one? A client scheduling renewal against a foreign
absolute clock breaks under clock skew; the relative `ttl_ms` must be
authoritative. Design does not say.

**D13 — Degenerate lease content unhandled.** Empty path list, missing or
zero `quota_kbps`, duplicate `path_id`s, or a `path_id` that collides with a
static/degraded path (different endpoint, same id — `PathLink` is keyed by
id, so a collision silently routes packets to the wrong transport). No
validation rules are specified. An all-zero lease ("server has nothing")
honored strictly means a live session that silently sends no media.

**D14 — Report failures other than 500.** U8 handles "500". A 404 on
`POST /v1/usage` means the server has lost the lease (restart, TTL sweep);
caching and retrying into a dead lease is wrong — the client should
re-request. 429, timeout, and garbage bodies are also unaddressed.

**D15 — The usage cache (U8) is unbounded.** A server down for an hour
accumulates one sample per 10 s with no bound or coalescing rule stated.

**D16 — Teardown race.** `DELETE /v1/leases` is async HTTP; `Stop()`
(path_session.cc:256-260) is synchronous on the queue and process exit may
kill the request. Harmless only because the server sweeps by TTL (§4.3 says
so) — but the design should say the release is fire-and-forget, or someone
will add a blocking wait on the media queue.

**D17 — Both endpoints lease, or one?** A call has two endpoints, each
running a `MultipathSession` (the harness builds both from the same
candidate list, multipath_e2e_harness.cc:723-724). §4.1's `endpoint_role`
implies both request leases, but nothing states it, and the quota semantics
of the two directions of one relay (separate queues, separate accounting) —
plus the receive-only side whose media quota is meaningless — are not
specified.

### 1.3 Races / threading

**D18 — Threading is never mentioned.** Every `MultipathSession` mutation
must run on `config_.queue` (path_session.h:185; `AddCandidatePath` DCHECKs
it, path_session.cc:217). Lease responses arrive from whatever thread the
HTTP client runs on. Applying a lease (`SetPathQuota`, adding candidates,
retiring paths) must be posted onto the queue; the 10 s usage reporter may
use the thread-safe `GetStats()` (path_session.h:239, mutex-guarded copy at
path_session.cc:930-933). None of this is in the design; it is the kind of
omission that produces a flaky DCHECK in the field.

**D19 — Renewal-in-flight vs expiry contradicts itself.** §4.2: on renewal
failure keep paths "直到 TTL 结束" (until TTL ends). U6: at TTL expiry paths
"进入冷却，不立即断开，等待续租结果" (enter cooldown, don't disconnect,
wait for renewal). These are different behaviors past the same deadline, and
"冷却" maps onto `kEvicted` + `evicted_cooldown_ms = 2000`
(path_controller.h:123), whose semantics are *this path misbehaved* — lease
expiry is not instability, and `Evict()` refuses to touch non-active paths
(path_controller.cc:685). One policy must be chosen (Q4).

### 1.4 API shape

**D20 — `SetPathQuota` on the session is fine as a seam, but the design's
enforcement description implies the session drops packets.** For the encoder
target and the scheduler to agree (the property that keeps this codebase
queue-free by construction), the quota must be folded into the controller's
rate output — `EffectiveRateKbps` — so that `drain_kbps_`, the quality
ladder, `aggregate_rate_kbps_`, and `SchedulerPaths` all derive from the same
clamped number (details in §4). A session-side drop would leave the encoder
targeting a rate the paths no longer drain.

**D21 — No aggregate quota in the contract, but E3 tests one.** E3 caps the
*total* at 5 Mbps. The contract only has per-path `quota_kbps`; a total is
only expressible by giving every path a share. If the server ever wants "at
most X regardless of path count", the contract needs `total_quota_kbps`; if
not, E3 should be re-stated as per-path quotas summing to 5 Mbps. Decide
before the contract is coded (Q8).

**D22 — `want: 20` has no floor.** If the server returns 3 paths, does the
client re-request with a larger `want`, top up from the static list, or run
with 3? Undefined.

### 1.5 Design test cases that cannot verify what they claim

**D23 — U1's "+5% tolerance" is meaningless without a window.** The token
bucket legitimately allows a full bucket plus one debt packet
(path_scheduler.cc:373-375): at quota 4000 kbps the bucket is 5000 B
(10 ms worth of rate) plus ~1200 B of debt, so a single pathological 10 ms
window can read ~24% over *that window's* share — but that same burst is
only ~1.2% of one second's quota budget, and steady state stays under 0.3%
over any ≥1 s window. The acceptance must state the measurement window
(recommend ≥1 s) and which bytes count (`tx_bytes` includes the 10-byte
`kPathFrameHeaderSize` per packet, path_session.cc:282).

**D24 — U4's "不出现丢包尖峰" is not assertable** in a lossy simulated
network (loss is random). The assertable claims are: the encoder target
falls to/below the quota share *before* the wire rate would exceed quota,
and the scheduler queue stays bounded. Re-state U4 that way.

**D25 — I2 cannot run in the current harness.** "Two sessions share one
pipe" needs two *pairs* of endpoints (or a queue shared across two network
instances); the harness has one network with one endpoint pair
(multipath_e2e_harness.cc:726). New test infrastructure is required, and
"无震荡" needs an operational definition (e.g. bound on encoder-target
switch count, or wire-rate variance over T).

**D26 — E4 measures the mock, not the client.** "申请耗时 < 200 ms" with a
mock server measures the mock; "选出的 10 条 RTT span < 100 ms" is decided by
what the server returns, not by client code — and with
`max_connect_probes = 2` (path_controller.h:77) probing 20 candidates takes
~1.5-2 s, so the number is not about the lease at all. The client-side,
verifiable version: candidates injected and handshakes started within X ms
of lease receipt.

**D27 — U7's "<1%" ground truth exists only in simulation** (the simulated
network counts exact bytes, `SimulatedPathMetrics.a_to_b_bytes`); in
production there is no reference. Also the compared quantity must be defined
(wire bytes incl. header, sent — not delivered — since lost packets still
count as sent).

**D28 — U6 is untestable as written because it contradicts §4.2** (D19);
pick the policy first.

---

## 2. Open questions for the human

The design's own five questions (§10) are folded in; the ones marked from
the design are noted. Recommendations are what the work breakdown assumes if
unanswered.

**Q1. Where does the server transport live, and on what stack?** (design
§10.1 + D10). Options: (a) abstract `LeaseServer` interface + JSON types
inside `modules/multipath`, HTTP/gRPC binding outside the module,
`FakeLeaseServer` in `testing/` for all tests; (b) real HTTPS client inside
the module (new deps, no precedent in this module). **Recommend (a)** — it
mirrors `PathLink`, keeps the module buildable and testable without a
network, and defers the stack choice to the server project. The Go/Rust/Node
question then becomes irrelevant to this repo.

**Q2. Who turns a leased `endpoint` into a working `PathLink`?** (D9).
Options: (a) new `PathEndpointProvider` callback in the config that the pool
calls per leased path (test impl: `SimulatedPathNetwork::AddPath`);
(b) embedder pre-registers links keyed by `path_id` and the pool only feeds
ids. **Recommend (a)** — it is one small seam and the harness already has
the exact shape (`AddPath`).

**Q3. Lease granularity.** (design §10.2). Options: per session-endpoint,
per device. **Recommend per session-endpoint** — the code has no device
identity today and `MultipathSessionConfig` is session-scoped; the server
can key devices via an auth header later (design §10.4 already reserves it).

**Q4. What happens at lease change / expiry?** (D11, D19). Options:
(a) retire paths not in the renewed lease after a grace period = remaining
`ttl_ms`, keep sending until then; (b) retire immediately on expiry;
(c) keep indefinitely. **Recommend (a)** — matches §4.2, bounded, and needs
the retirement mechanism of D7 (quota 0 + "retired" flag that blocks
handshake restarts), not a new eviction reason. U6 must be rewritten to
match whichever is chosen.

**Q5. Are probes exempt from the quota, and what probes when quota binds?**
(D4, D14/B5). Options: (a) probes exempt, but growth and group probes are
*suppressed* on quota-bound paths (quota < current capacity estimate);
(b) probes clamped to quota; (c) fully exempt, no suppression. **Recommend
(a)** — connect probes must be exempt or a quota-0 path can never be
measured (U2 is impossible otherwise), and without suppression a quota-bound
path probes upward forever, re-creating the cross-machine contention the
control plane exists to prevent (growth probes push capacity × 250%,
path_controller.cc:997-1000; group probes push the cap +130% of delivery,
path_controller.cc:1129-1134).

**Q6. What is `quota_dropped_packets`?** (D2). Options: (a) count (i) wire
bytes sent while a path's bucket was in debt (`quota_overage_bytes`, proves
the hard cap) and (ii) packets dropped by the aging valve while the path was
quota-bound (`quota_dropped_packets` — the honest measure of "your quota
starved me"); (b) drop non-stale packets over quota and count them
(rejected: see D2). **Recommend (a)**; the design's acceptance "超发率 <5%"
then reads on (i) over a stated window and "quota starvation" reads on (ii).

**Q7. Where does the degraded static list come from?** (design §10.5).
Options: (a) caller-supplied candidates only — i.e. degradation is "keep
using whatever the embedder already added, no quota"; (b) built-in compiled
list; (c) config file. **Recommend (a)**: today candidates *always* come
from the caller (there is no built-in list anywhere; the harness builds its
own, multipath_e2e_harness.cc:596+). (a) adds no new config surface and is
exactly today's behavior; the lease then only *adds* candidates and adjusts
quotas on top. Fold in the zero-quota policy (D13): zero quota on leased
paths never removes the caller's fallback candidates.

**Q8. Aggregate quota in the contract?** (D21). Options: (a) per-path only,
E3 restated as per-path shares; (b) add `total_quota_kbps`. **Recommend (a)
for v1**; (b) is a one-field addition later if the server needs it.

Settled without asking: quota unit kbps (matches every `_kbps` in the code,
design §10.3); auth none for v1, header reserved (design §10.4).

---

## 3. Work breakdown

Ordering rule: every step compiles, existing tests pass, and behavior is
unchanged unless the step's tests say otherwise. Quotas default to 0 =
unlimited, so steps 1-3 are inert until a quota is set, which is what
protects the 8-scenario acceptance (§6).

**Step 1 — Quota plumbing, no behavior change.**
Files: `path_controller.h/.cc`, `path_session.h/.cc`.
Change: `PathRuntime::quota_kbps = 0` ("0 = unlimited"),
`PathController::SetPathQuota(path_id, kbps)` (queue-bound), `quota_kbps` +
`quota_bound()` on `PathSnapshot`, `MultipathSession::SetPathQuota`
forwarding, `SessionStats::paths` carries it. No clamp anywhere yet.
Test: `PathControllerTest.SetPathQuotaIsReflectedInSnapshot`,
`MultipathSessionTest.SetPathQuotaRequiresQueue` (existing DCHECK culture:
assert the queue contract).
Regression signal: `Snapshots()` output for existing tests unchanged
(no new fields where old ones are read), all existing tests green.

**Step 2 — Quota clamp in the rate output (the hard cap).**
Files: `path_controller.h/.cc`, `path_session.h/.cc`.
Change: clamp inside `EffectiveRateKbps` (path_controller.cc:1587) —
`min(result, quota)` when `quota > 0` — which is the single choke point
feeding `UpdateAggregate` (rate + `drain_kbps_`, path_controller.cc:1560-1568),
`aggregate_rate_kbps_`, and `SchedulerPaths` (path_controller.cc:1668).
Leave the `probe_rate_kbps` branch of `SchedulerPaths`
(path_controller.cc:1678-1682) untouched (Q5). Suppress growth probes
(RunRateControl gates at path_controller.cc:903-906 and 983-988) and group
probes (`StartGroupProbe`, path_controller.cc:1051) on quota-bound paths.
`MediaRateCapKbps` needs no change: `drain_kbps_` is already ≤ Σquota after
the clamp, so the 4K peak logic (path_controller.cc:1638-1642) stacks
correctly on top.
Test: new `PathControllerQuotaTest` fixture (drives the controller directly:
`AddCandidate` + `OnHandshakeAck` + `OnPingEcho`/`OnReport` feeds — the
`Sink` interface is one method, path_controller.h:210-216, so no network is
needed):
- `QuotaCapsRateAndDrain` — capacity 8 Mbps, quota 4 Mbps ⇒
  `rate_kbps ≤ 4000`, `drain_kbps_ ≤ 4000`, `EncoderTargetKbps()` follows
  the quality ladder of the clamped drain.
- `ConnectProbeIgnoresQuota` — quota 0 path still runs
  `connect_probe_steps` and measures capacity (U2).
- `QuotaBoundPathDoesNotGrowthProbe` — quota < capacity ⇒ no
  `StartCapacityProbe` for `probe_duration_ms`-long windows.
- `GroupProbeSuppressedWhenAnyMemberQuotaBound`.
Regression signal: with all quotas 0, `SchedulerPaths` output must be
bit-identical to today (guard with a golden test over
`RunSimulatedPipelineSession(seed=7)` snapshot — the existing
`SimulatedPipelineTest` fixtures).

**Step 3 — Quota counters.**
Files: `path_scheduler.h/.cc`, `path_controller.h/.cc`, `path_session.h/.cc`.
Change: `SchedulerPathStats::quota_overage_bytes` (wire bytes emitted while
`credits < 0` in `Emit`, path_scheduler.cc:428-429);
`scheduler_.SetQuotaBound(path_id, bool)` fed from the controller's clamp;
`SchedulerStats::quota_dropped_packets` incremented in `DropStaleHead` and
the `IsStale` drop in `Pump` (path_scheduler.cc:404-416, 501-506) only while
the dropped frame's path is quota-bound. Both surface in `SessionStats`.
Test (extends `TransportPair`, multipath_unittest.cc:538):
- `QuotaOverageIsNearlyZeroUnderSteadyRate`.
- `QuotaCutCountsDroppedPacketsAndHaltsWireWithinOneTick` (U3: set rate
  4000, pump, re-`SetPaths` at 2000, assert wire rate ≤ new cap after one
  refill and `quota_dropped_packets` ≥ 0 increments only for quota-bound
  paths).
Regression signal: with `SetQuotaBound` never called, `SchedulerStats`
totals identical to today (the existing
`MediaRateCapBoundsSentBytesAndControlBypassesIt` test,
multipath_unittest.cc:2132, must stay byte-exact).

**Step 4 — Lease contract types + `LeaseServer` seam + fake.**
Files: new `modules/multipath/lease_types.h`, `lease_server.h`,
`testing/fake_lease_server.{h,cc}`; `BUILD.gn` (new sources; `multipath_sim`
grows the fake).
Change: structs for `LeaseRequest/LeaseResponse/UsageReport` with
`client_session_uuid` (not `session_id`, D8), relative `ttl_ms` as the
authoritative expiry (D12), per-path `quota_kbps`, direction-explicit usage
fields (D5). Response validation (D13): non-empty ids, `quota_kbps ≥ 0`,
dedupe, reject unknown kinds. `FakeLeaseServer` scripted responses
(success/500/404/timeout/garbage/malformed).
Test: `LeaseTypesTest.RoundTripAndValidate` (incl. the degenerate cases of
D13), `FakeLeaseServerTest.ScriptedFailures`.
Regression signal: additive only; nothing existing touched.

**Step 5 — `LeaseClient` state machine.**
Files: new `modules/multipath/lease_client.{h,cc}`.
Change: request → apply → renew at 80% of `ttl_ms` → release on teardown
(fire-and-forget, D16); exponential backoff with jitter on failure; usage
cache bounded + latest-wins (D15); 404-on-report ⇒ treat lease as lost and
re-request (D14); all session mutations posted onto `config_.queue` (D18).
Test: `LeaseClientTest.RenewsAtEightyPercent`,
`LeaseClientTest.BacksOffOnUnreachable` (U5's backoff half),
`LeaseClientTest.CachesUsageOn500AndRetries`,
`LeaseClientTest.ReRequestsAfter404`,
`LeaseClientTest.ReleasesOnStopWithoutBlocking`.
Regression signal: nothing existing imports it yet.

**Step 6 — `PathPool`: inject, dedupe, retire, fallback.**
Files: new `modules/multipath/path_pool.{h,cc}`; `path_controller.h/.cc`
(retirement flag consulted in `MaintainHandshakes`, path_controller.cc:715-761,
and `RunSelection` eligibility, path_controller.cc:1419-1454);
`path_session.h/.cc` (`AddCandidatesFromLease`).
Change: dedupe by id (D7/DCHECK at path_controller.cc:119), apply quotas,
retire paths that left the lease (quota 0 + retired flag: no handshake
restarts, ineligible for selection, stays in `paths_` — no index surgery in
`group_parent_`/`co_overuse_*`), lease change migrates per Q4(a). Degraded
mode per Q7(a): lease failure = keep caller's candidates, no quota.
Test: `PathPoolTest.DedupesRenewalPaths` (renewal returning the same ids
must not re-`AddCandidate`),
`PathPoolTest.RetiredPathStopsHandshakeChatter`,
`PathPoolTest.LeaseShrinkMigratesWithinTtl`,
`PathControllerTest.RetiredPathIsNeverSelected`.
Regression signal: existing `AddCandidatePath` flow untouched; the eviction
rules that the stability tests depend on
(`PathStabilityTest.*`, `SimulatedPipelineTest.SelectsTenFromTwentyAndEvictsUnstable`)
unchanged — retirement is a *new* state, not a reuse of `kEvicted` (D19).

**Step 7 — Usage reporting.**
Files: `path_session.h/.cc` (build a `UsageSnapshot` on the queue from
`GetStats()` + controller snapshots: per-path tx/rx deltas over the window,
outbound loss from received `PathReportMessage` counters (D5), eviction
diffs), `lease_client.cc` (ship it), new reason-mapping table
`EvictionReasonToContract()` covering the actual strings
(path_stability.cc:58-67, path_controller.cc:949, 1449).
Test: `UsageReportTest.CountersMatchNetworkWithinOnePercent` (U7, against
`SimulatedPathNetwork::GetMetrics()` on wire bytes incl. header, D27),
`UsageReportTest.EvictionReasonMapping`,
`UsageReportTest.SurvivesServerErrors` (500 cache / 404 re-request).
Regression signal: reporting is read-only over existing counters; a bug
shows up as wrong `SessionStats` — the existing stats tests would catch
field drift.

**Step 8 — Harness, acceptance, docs.**
Files: `testing/multipath_e2e_harness.{h,cc}`, `testing/simulated_path_network.{h,cc}`
(cross-session shared bottleneck for I2), `testing/fake_lease_server.*`
wiring, harness flags (`--lease=fake|unreachable`, `--quota=...`),
`testing/run_deliverables.sh`, `docs/` updates (contract, deployment,
degradation — design §9 last item).
Change: scenarios E1 (8 existing scenarios run with quotas on via the fake
server), E2 (20% loss + quota), E3 (per-path quotas summing to 5 Mbps ⇒
720p), E4-client (candidates injected within X ms of lease receipt — the
D26 restatement), I1/I3/I4 as harness scenarios; I2 needs the new
cross-session shared queue (D25).
Test: harness runs are binary runs (`multipath_e2e_harness --list`, one
scenario per run — there is no gtest wrapper for the harness today,
BUILD.gn:144-151); if gtest wrappers are wanted that is new work to scope
separately.
Regression signal: the 8 scenario names and their checks must be untouched;
new scenarios are additions.

---

## 4. Quota enforcement design

### 4.1 Where the cap is applied

One clamp, one place: inside `PathController::EffectiveRateKbps`
(path_controller.cc:1587-1613), the function that already resolves the
per-path wire rate after the shared-bottleneck group share. Everything
downstream reads it:

- `UpdateAggregate` (path_controller.cc:1548-1570) computes
  `path.rate_kbps` (→ `SchedulerPaths`, path_controller.cc:1683-1685 →
  `scheduler_.SetPaths`, path_session.cc:765 → the token-bucket refill rate,
  path_scheduler.cc:349-351) and `drain_kbps_` (→ `quality_.Update`,
  path_controller.cc:1584 → media budget → `EncoderTargetKbps`,
  path_controller.cc:1615 → the encoder via `MultipathRateSource`).
- `aggregate_rate_kbps_` (path_controller.cc:1564) and therefore
  `SessionStats::aggregate_rate_kbps`.

Clamping there means the **scheduler's shape and the encoder's target move
together** — the invariant that keeps this pipeline queue-free. A clamp only
in the scheduler (D20) would leave the encoder producing 4K into paths that
shape at quota; a clamp only on the encoder target (D3's shape) would leave
the scheduler willing to overdrive.

The hard-cap property then comes for free from machinery that already
exists: `Refill` grants `rate_kbps` worth of credit per ms into a
`max(2600 B, rate × 1.25 B)` bucket (path_scheduler.cc:84-88, 340-352);
`PickSlot` only hands out a packet when `credits ≥ min(bytes, bucket)`
(path_scheduler.cc:375) — so sustained media+parity+rtx rate ≤ quota on any
window ≥ bucket, with a bounded burst (bucket + one debt packet).

### 4.2 Soft limit

No new 0.8 factor (D3). The clamped `drain_kbps_` flows into
`quality_.Update` and `MediaBudgetKbps` takes 80% of (usable − overhead)
(quality_policy.cc:27, 77-79) — that is the calibrated margin. Under quota
the ladder steps down exactly as it does under a slow link today, which is
what E3 asserts (720p needs 3000 kbps of media budget ≈ 3750 kbps of usable
bandwidth; per-path quotas summing to 5 Mbps sit above that, so the
assertion "drops to 720p, stays at 30 fps" is consistent).

### 4.3 Probes

- **Connect probes are quota-exempt.** Without this, a quota-0 path can
  never be measured (U2 dies) and a freshly leased path can never learn its
  capacity. The probe branch of `SchedulerPaths` (path_controller.cc:1678-1682)
  keeps writing `probe_rate_kbps` unclamped. Control traffic was already
  exempt from shaping entirely (`SendOnPath` never checks credits,
  path_scheduler.cc:148-164; RTCP goes out at once, path_scheduler.cc:179-183),
  so handshake/ping/report/health keep flowing on a quota-0 path.
- **Growth and group probes are suppressed while quota binds** (quota > 0
  and quota ≤ capacity estimate): gates added at path_controller.cc:903-906
  and 983-988, and a membership check in `StartGroupProbe`
  (path_controller.cc:1051). Rationale: the step is capacity × 250%
  (path_controller.cc:997-1000) / cap +130% (path_controller.cc:1129-1134)
  — probing past the quota measures capacity the server forbids using, and
  the padding is exactly the cross-machine contention the control plane
  exists to stop. Consequence: a quota-bound path's capacity estimate
  freezes at quota; that is correct, and it also stops the
  `saturated`-driven ambient growth (path_controller.cc:961-975) from
  inflating estimates pointlessly — worth also gating `want_more`-driven
  growth on the same predicate.

### 4.4 Packets already queued when the quota drops (U3)

Nothing new is needed; the existing pipeline absorbs it in layers:

1. The clamp lands at the next control pass — `UpdateAggregate` runs in
   `Tick` every `control_interval_ms = 25` ms (path_controller.cc:705-713),
   then `ApplyControllerOutput` (path_session.cc:763-772) re-`SetPaths`
   within one `kPathTick = 5` ms fast tick (path_session.cc:246-250). Wire
   rate is at the new cap within ≤ 30 ms plus one bucket.
2. The scheduler queue builds briefly; `queue_time_ms` rises
   (path_scheduler.cc:583-594), the session's EWMA crosses
   `kQueuePushbackStartMs = 100` (path_session.cc:29) and scales the encoder
   target down (path_session.cc:829-834) within ~100-300 ms.
3. Frames older than `frame_max_age_ms = 150` are dropped whole by
   `DropStaleHead` (path_scheduler.cc:400-416) — counted (as quota drops
   per step 3 of §3, since the path is quota-bound).
4. The quality ladder follows the new drain through its ~200 ms EMA and
   dwell (quality_policy.h:194, 306-309).

Total settle ≈ 0.5 s, comfortably inside U3's 2 s. **Deliberately not
done:** dropping non-stale queued packets (D2) — it breaks frames on
purpose and, worse, would corrupt RS groups that `AddMediaPacket`
(path_scheduler.cc:227) already accounted.

### 4.5 Counting

- `quota_overage_bytes` per path: wire bytes emitted while `credits < 0`
  (the debt packet of path_scheduler.cc:373-375). Expected ≈ 0; this is the
  number the "超发率 <5%" acceptance reads (over a ≥1 s window, D23).
- `quota_dropped_packets`: stale-valve drops (`DropStaleHead` and the
  `IsStale` drop in `Pump`, path_scheduler.cc:404-416, 501-506) while the
  path was quota-bound. This is the honest "your quota starved me" signal
  for the server; counting those packets only as generic
  `stale_packets_dropped` would hide quota starvation from both the server
  and the tests.
- Direction fix for the usage report (D5): outbound per-path loss comes from
  the received `PathReportMessage` counters (delta over the report window),
  not from `PathWireStats.lost_packets`, which is inbound.

---

## 5. Test plan

Existing fixtures: `TransportPair` (scheduler + reassembler +
`FakePathNetwork`, multipath_unittest.cc:538-637) for scheduler-level
claims; `SimulatedPipelineTest` (model session, deterministic seed) for
pipeline-level claims; the harness binary for acceptance. There is no
direct `PathController` unit test today — the plan adds one (fixture drives
`AddCandidate`/`OnHandshakeAck`/`OnPingEcho`/`OnReport`/`Tick` with a fake
`Sink`; all inputs are plain structs, path_controller.cc:161-444).

Unit tests (new, by step):

| Step | Test | Asserts |
|---|---|---|
| 1 | `PathControllerTest.SetPathQuotaIsReflectedInSnapshot` | `Snapshots()[i].quota_kbps` and `quota_bound()` track the setter; quota 0 = unlimited. |
| 1 | `MultipathSessionTest.SetPathQuotaForwardsToController` | Session seam forwards; snapshot shows it. |
| 2 | `PathControllerQuotaTest.QuotaCapsRateAndDrain` | Capacity 8 Mbps, quota 4 ⇒ `rate_kbps ≤ 4000`, `drain_kbps_ ≤ 4000`, `EncoderTargetKbps()` = ladder(clamped drain). |
| 2 | `PathControllerQuotaTest.ConnectProbeIgnoresQuota` | Quota-0 path completes `connect_probe_steps` and reports capacity in the 2-10 Mbps band (U2). |
| 2 | `PathControllerQuotaTest.QuotaBoundPathDoesNotGrowthProbe` | quota < capacity ⇒ no growth probe starts within `probe_cooldown_ms × 4`. |
| 2 | `PathControllerQuotaTest.GroupProbeSuppressedWhenAnyMemberQuotaBound` | No `GroupProbe` starts while a member is quota-bound. |
| 2 | `PathControllerQuotaTest.UnlimitedQuotasMatchBaseline` | Golden: with quota 0 everywhere, `SchedulerPaths`/`MediaRateCapKbps` equal the pre-change values on a fixed seed. |
| 3 | `PathTransportTest.QuotaOverageIsNearlyZeroUnderSteadyRate` | `quota_overage_bytes` is a few debt packets at most and ≤1% of sent bytes over every ≥1 s window, at offered rate == quota (D23: the debt packet is the only legitimate overage). |
| 3 | `PathTransportTest.QuotaCutHaltsWireWithinOneTickAndCountsDrops` | Rate 4000 → 2000: wire rate ≤ 2000 (+tolerance) after ≤ 30 ms; `quota_dropped_packets` counts only quota-bound paths' stale drops. |
| 3 | `PathTransportTest.ControlBypassesQuota` | quota 0 path still delivers RTCP/handshake/ping/report (mirrors `ControlTrafficBypassesAFullMediaQueueAndIsRedundant`, multipath_unittest.cc:797). |
| 4 | `LeaseTypesTest.RoundTripAndValidate` | JSON round trip; rejects empty ids, negative quota, duplicate ids (D13). |
| 5 | `LeaseClientTest.RenewsAtEightyPercent` | Renewal POST fires at 0.8 × `ttl_ms` (relative clock, D12). |
| 5 | `LeaseClientTest.BacksOffOnUnreachable` | Attempt intervals grow exponentially with jitter; media unaffected (U5's backoff half). |
| 5 | `LeaseClientTest.CachesUsageOn500AndRetries` | 500 ⇒ sample cached (bounded, D15), retried next period, no media stall (U8). |
| 5 | `LeaseClientTest.ReRequestsAfter404` | 404 on usage ⇒ lease marked lost, new lease requested (D14). |
| 5 | `LeaseClientTest.ReleasesOnStopWithoutBlocking` | `Stop()` returns synchronously; release is fire-and-forget (D16). |
| 6 | `PathPoolTest.DedupesRenewalPaths` | Renewal with same ids does not re-add (would hit the `RTC_DCHECK` at path_controller.cc:119). |
| 6 | `PathPoolTest.RetiredPathStopsHandshakeChatter` | After retirement, no handshake packets on the wire across `failed_retry_ms × 3`. |
| 6 | `PathPoolTest.LeaseShrinkMigratesWithinTtl` | Shrink at T keeps retired path until `ttl_ms`, then quota 0 + ineligible; media never stalls (Q4a). |
| 6 | `PathControllerTest.RetiredPathIsNeverSelected` | Retired path excluded from eligibility (path_controller.cc:1419+ gate). |
| 7 | `UsageReportTest.CountersMatchNetworkWithinOnePercent` | 10 s window: per-path tx deltas vs `SimulatedPathMetrics.a_to_b_bytes` (wire bytes incl. header, sent not delivered — D27); outbound loss vs report-derived deltas. |
| 7 | `UsageReportTest.EvictionReasonMapping` | Every actual reason string maps to a contract enum; window-scoped (diff of `evictions`, D6). |
| 7 | `UsageReportTest.SurvivesServerErrors` | 500/timeout/404 sequences keep media flowing and converge to a healthy lease. |

Harness / acceptance (binary runs, step 8):

- **E1**: `sweep, loss20, direct_blackhole, shared_uplink, manual_1080p,
  vp8, av1, real_time` (multipath_e2e_harness.cc:1940-1942) run with the
  fake lease server issuing generous quotas; all existing checks pass.
- **E2**: `loss20` + per-path quota ≈ link capacity: display ratio within
  2 points of the quota-free run.
- **E3**: per-path quotas summing to 5 Mbps: resolution settles at 720p,
  fps stays 30, no crash; wire rate ≤ quota.
- **E4-client**: lease receipt → candidates injected + handshakes started
  within a stated bound (restated per D26).
- **I1/I3/I4**: full flow; server restart mid-call (new lease migrates per
  Q4a, media uninterrupted); relay failure evicts + reports reason +
  replacement requested.
- **I2**: two endpoint pairs sharing one bottleneck queue (needs the new
  cross-session shared queue, D25); Σ wire rate ≤ quota sum; encoder-target
  switch count bounded (the "无震荡" operationalization).

Design test cases flagged untestable as written: U1 (window undefined,
D23), U4 ("no loss spike", D24), U6 (contradicts §4.2, D19/D28), I2
(no harness support, D25), E4 (measures the mock / server-chosen property,
D26), U7 (ground truth simulation-only, D27).

---

## 6. Risks

**R1 — The 8-scenario acceptance.** All existing scenarios run with no
lease server and no quotas. The protection is structural: quotas default to
0 = unlimited and the clamp is a `min()` on a number that is 0-effective
never. The realistic ways to break acceptance are (a) clamping the *probe*
rate (would cap initial capacity estimates; paths would fall out of the
2-10 Mbps band and get evicted at path_controller.cc:1442-1452 — hence the
connect-probe exemption, Q5), (b) suppressing probes with the predicate
inverted (quota 0 accidentally "bound"), and (c) the retirement flag
leaking into selection for non-retired paths. Mitigations: the golden
baseline test of step 2 and keeping retirement a new state rather than a
`kEvicted` reuse (D19).

**R2 — The 4K peak cap (40 Mbps, path_types.h:28).** `MediaRateCapKbps`
(path_controller.cc:1630-1644) takes `min(drain_kbps_, peak − reserve)`.
Since the quota clamp is *upstream* of `drain_kbps_`, quota and peak compose
correctly. The failure mode to avoid is any quota applied only at the
scheduler (D20): the encoder would keep the 4K target while paths shape
down, the queue explodes, `DropStaleHead` shreds frames, the receive-health
bars fire, and the peak cap's own accounting (`EncoderTargetKbps`'s parity
pricing, path_controller.cc:1615-1628) is computed against a `drain` that no
longer matches the wire. Also note quota interacts with the peak at E3-like
sizes: quotas summing below ~31 Mbps usable make 4K unreachable by the
ladder's own thresholds (quality_policy.cc:25: 4K needs a 25 Mbps media
budget ≈ 31+ usable) — that is intended degradation, not a bug, but the
acceptance must not be surprised by it.

**R3 — The receive-health work.** Quota starvation is *indistinguishable
from congestion* to the health bars: sustained quota-bound sending produces
incomplete windows and low decode ratio, which forces downgrades and then
holds the ladder down for `health_recovery_dwell_ms = 8000` ms
(quality_policy.h:240). Two consequences: (a) E2's "within 2 points of the
quota-free run" can fail if quotas are set near the link capacity — the
harness quota scenario must leave the same headroom the ladder expects;
(b) the health messages themselves are control traffic and stay exempt from
quota (control bypasses shaping, path_scheduler.cc:148-164), so feedback
keeps flowing on quota-0 paths — that invariant must be preserved by any
future "enforce harder" change, or the health feedback (the newest
acceptance surface) silently dies on exactly the paths that are struggling.

**R4 — Probing machinery vs quota (Q5).** If suppression is incomplete
(per-path gates done, group probes forgotten), quota-bound paths keep
pushing capacity × 250% bursts onto shared links — the control plane would
actively cause the contention it was built to prevent, and I2's
"no oscillation" check would fail with quota *on* while passing with quota
off. The step-2 group-probe test exists for exactly this.

**R5 — Retirement state machine.** Getting D7/Q4 wrong in either direction
is bad: too aggressive (retire on a transient renewal failure) drops working
media paths; too soft (no retirement) re-creates the per-packet linear-scan
and handshake-chatter growth. The `ttl_ms` grace of Q4(a) plus the
handshake-chatter test bound both.

**R6 — Harness scope creep.** I2's cross-session shared queue and gtest
wrappers for harness scenarios are new infrastructure; if they slip, the
plan still lands with E1/E2/E3 + unit coverage, and I2 remains an explicit
gap rather than a silent omission.
