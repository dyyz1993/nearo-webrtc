# nearo

Production pieces of the nearo multipath transport that live outside the
`modules/multipath` library: the real UDP path link, the scheduling /
relay server, and the deployment pieces of both.

```
transport/udp_path_link.{h,cc}   one UDP socket per path; the PathLink a
                                 deployed MultipathSession binds to
lease/config.{h,cc}              the server's `key = value` config file
lease/token_auth.{h,cc}          bearer token, constant time compare
lease/lease_store.{h,cc}         lease bookkeeping: path allocation, the
                                 pairing of the two endpoints of a
                                 session, TTLs, usage accumulation
lease/http_server.{h,cc}         one request per connection HTTP/1.1
lease/control_plane.{h,cc}       routing, auth, the contract's JSON
lease/relay.{h,cc}               the UDP media relay, one port per path,
                                 two learned peers per port
lease/lease_main.cc              the executable's poll loop
deploy/                          config example, systemd unit, Dockerfile,
                                 the link shaper for real link runs
```

Build: `autoninja -C out/Default nearo_lease_server nearo_lease_server_unittest`.
Tests: `./out/Default/nearo_lease_server_unittest`.

## The scheduling / relay server

One process, one thread, one poll loop over the control plane's TCP
connections and the media relay's UDP ports. Front end: run it behind a
TLS terminating reverse proxy and keep the plain HTTP listener on a
private address (the bearer token travels in the clear).

```
nearo_lease_server --config=/etc/nearo/lease-server.conf
```

The config file and every knob are documented in
`deploy/lease-server.conf.example`. Deployment: `deploy/` has a systemd
unit and a Dockerfile; both expect a pre-built binary, a token file
(`head -c 32 /dev/urandom | base64 > token`, mode 600) and a config that
names the token's path.

### HTTP contract (docs/multipath-control-plane.md, section 4)

Every `/v1/*` call carries `Authorization: Bearer <token>`, compared in
constant time; a miss is `401 {"error":"unauthorized"}` and an access log
line marked `auth=reject`. `GET /healthz` is open on purpose. The token
is never logged.

| Call | Request | Response |
|---|---|---|
| `POST /v1/leases` | `{"session_id", "endpoint_role": "controlled"\|"controller", "want": N, "region": ""}` | `200 {"lease_id", "ttl_ms", "total_quota_kbps", "paths":[{"path_id","kind":"relay","endpoint":"ip:port","quota_kbps","ttl_ms"}]}` |
| `POST /v1/leases/{id}/renew` | - | `200`, same shape; `404` when gone |
| `POST /v1/usage` | `{"lease_id", "window_ms", "paths":[{"path_id","tx_bytes","rx_bytes","lost_packets","expected_packets","quota_overage_bytes","evicted_reason"}]}` | `200 {}`; `404` when the lease is gone |
| `DELETE /v1/leases/{id}` | - | `204`, idempotent |
| `GET /v1/stats` | - | `200` sessions, leases, per path byte counters |
| `GET /healthz` | - | `200 ok` |

Rules the store implements:

- Both endpoint roles of a session get the **same lease and the same path
  set**, so the candidate lists of the two ends match.
- A repeated request of either role returns the existing lease unchanged.
- A relay path belongs to exactly one session; new sessions take free
  ports (lowest first). Exhausted ports or a full session table are
  `503 {"error":"at capacity"}`.
- Expiry is relative (`ttl_ms`); the server sweeps leases past their TTL
  once a second and frees their ports.
- `400` on malformed input, `404` on unknown leases, `503` on capacity.

The media relay learns the (at most two) source addresses that send to a
leased port and forwards between them; a third source is dropped and
counted. A port whose lease goes away forgets what it learned.

## The two process demo (nearo_sender / nearo_receiver)

```
bash nearo/deploy/demo.sh --duration 35
```

One key: it generates the y4m input (ffmpeg, 1280x720@60), starts the
scheduling / relay server, starts two link shaper instances (RTT
200-300 ms, ~20% loss on every media datagram; see the shaper section
below), starts the receiver and the sender, waits for the session to
run for the requested duration, and merges the two endpoint reports
into a summary: displayed fps, measured RTTs, wire loss, the control
plane's lease grants/releases, and each path's share of the received
bytes (they sum to 100%).

- `nearo_sender` reads a y4m file, scales it to the resolution the
  quality policy picks, encodes VP9 and pushes it through a real
  `MultipathSession` over the relay paths its half of the session
  leased.
- `nearo_receiver` receives the session's media over the same path set
  (the two roles get one lease), decodes and displays it (per second
  stats on stdout, a low fps y4m dump with `--dump`), feeds its render
  count back to the sender, and reports per path contribution.

The endpoint halves are told apart by `--remote_ip`: each aims its
sockets at its own link shaper instance (127.0.0.2 for the sender,
127.0.0.3 for the receiver), which fronts the relay ports. Without the
shapers (`--no-netem`) both sides aim straight at the relay.

`--token` with a wrong token degrades the endpoint to no lease: it runs
with zero relay paths and says so in its report (`has_lease: false`).

Measured on the reference box (35 s, RTT 210-310 ms, loss 14-21%): 10
of 10 paths carried media, contributions 6-20% per path summing to
100%, display 1585 frames decoded / 104 dropped, 0 freezes, display
fps mean 49 in the steady window (dips during policy rung switches;
see the M3 note in the production report).

The receiving endpoint also wires the module's dead gap rescue
(`MultipathSessionConfig::request_key_frame` ->
`VideoReceiveStreamInterface::GenerateKeyFrame()`, called on the session
queue): a frame released with a hole the RTX path never filled asks the
sender for a key frame instead of waiting out the standard 3 s
no-decodable-frame timeout. The session rate limits it to one request
per watchdog window (`2x min active RTT + 200 ms`).

## The link shaper (real link runs)

The kernel this is developed on has no `sch_netem` (the module is not
built and cannot be loaded), so the fixed delay and uniform loss of a
"real link" test run come from `deploy/link_shaper.cc`: a standalone UDP
middlebox on a second loopback address. Endpoints keep their real kernel
UDP sockets and aim them at the shaper, which holds each datagram for
its port's tier delay, drops it with the configured probability, or
forwards it to the endpoint socket of the same port. The sessions
measure exactly the RTT and loss the shaper is configured for.

```
g++ -O2 -std=c++17 -Wall -Wextra -pthread -o link_shaper deploy/link_shaper.cc
./link_shaper --port_base=43008 --paths=20 --tiers=100,125,150 --loss=0.20
```

With `--tiers=100,125,150` (one way, ms), path `i` of a run sits in tier
`i % 3`, so a session sees RTTs of 200/250/300 ms. The harness runs
against it with `--wire=udp --udp_port_base=43008 --udp_remote_ip=127.0.0.2`.
The shaper holds no kernel state; stopping it is the whole cleanup.

## Data flow of a session (for operators)

1. The endpoint's `LeaseClient` posts `/v1/leases` with its session uuid
   and role; the answer's `endpoint` fields feed `UdpPathNetwork::AddPath`.
2. Media flows through the relay ports; usage windows go to `/v1/usage`
   every `usage_interval_ms` (5 s for the demo endpoints).
3. Renewal happens inside the TTL (the client renews at 80% of it);
   release is `DELETE /v1/leases/{id}` on normal teardown, TTL sweep on
   abnormal.
4. `GET /v1/stats` is the operator's view: sessions, leases, and per path
   byte and loss counters.

## Link changes (round 5)

- The shared-bottleneck cap is now maintained by asking: a bounded probe
  ask either fits the link ("carried", the raise stays) or the link
  queues it and the verdict writes the cap from the link's peak delivery
  (`refused-reask` in the verbose trace, `cap_writes_refused_reask` in
  `estimate_counters`). A link that shrinks is corrected without waiting
  for a loss window.
- When every path goes silent at once (a blink), the death verdict waits
  `feedback_lost_grace_ms` (1 s) longer; the paths keep their capacities
  and come back without a handshake when the echoes return.
