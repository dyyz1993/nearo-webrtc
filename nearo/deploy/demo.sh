#!/bin/bash
# nearo two process demo: one key run.
#
#   bash nearo/deploy/demo.sh --duration 35
#
# Starts the scheduling / relay server, the two link shaper instances
# (RTT 200-300 ms, uniform ~20% loss on every media datagram - the
# kernel here has no sch_netem, so the shaping runs in the user space
# process nearo/deploy/link_shaper.cc; see nearo/README.md), then the
# receiving and the sending endpoint. At the end it merges the two JSON
# reports into a summary (path count, per path contribution, fps, RTT,
# loss) and prints it.
#
# A hard killed previous run leaves processes behind; before starting,
# anything listening on this demo's ports whose executable is one of
# this checkout's demo binaries (or the shaper built from it) is reaped
# by pid. A port held by a foreign program stops the run instead - the
# script never kills a process it cannot identify.
#
# The run leaves no kernel state behind: the shaper is a user space
# process, and the script verifies lo carries no qdiscs on exit.
set -u
DURATION=35
WANT=10
FPS=60
SESSION=demo
RUN=/tmp/nearo-demo
NO_NETEM=0
NO_REAP=0
ALLOW_NOISY=0
while [ $# -gt 0 ]; do
  case "$1" in
    --duration) DURATION="$2"; shift 2;;
    --want) WANT="$2"; shift 2;;
    --fps) FPS="$2"; shift 2;;
    --session) SESSION="$2"; shift 2;;
    --no-netem) NO_NETEM=1; shift;;
    --no-reap) NO_REAP=1; shift;;
    --allow-noisy) ALLOW_NOISY=1; shift;;
    --run-dir) RUN="$2"; shift 2;;
    *) echo "unknown arg $1"; exit 2;;
  esac
done

# Environment gate: a run on a loaded machine measures the machine, not
# the product - the encoder sheds frames and the judge reads the shed as
# a policy failure. load1 above this refuses the run; --allow-noisy
# overrules for diagnostic runs (the judge then marks them INVALID if the
# encoder queue actually starved).
LOAD1=$(cut -d' ' -f1 /proc/loadavg 2>/dev/null || echo 0)
if [ "$ALLOW_NOISY" = "0" ] && \
   awk -v l="$LOAD1" 'BEGIN { exit !(l > 0.5) }'; then
  echo "ENV: NOISY (load1 $LOAD1 > 0.5); wait for a quiet machine or pass --allow-noisy"
  exit 3
fi
hint="$(pgrep -af 'ninja|autoninja|clang|isolate' 2>/dev/null | grep -v pgrep | head -5)"
if [ -n "$hint" ]; then
  echo "ENV: build-like processes running (hint only):"
  echo "$hint"
fi
echo "ENV: OK (load1 $LOAD1)"

cd "$(dirname "$0")/../.." || exit 1
ROOT="$(pwd)"
for bin in out/Default/nearo_lease_server out/Default/nearo_sender \
           out/Default/nearo_receiver /tmp/link_shaper; do
  if [ ! -x "$bin" ]; then
    echo "missing $bin"
    echo "build: autoninja -C out/Default nearo_lease_server nearo_sender nearo_receiver"
    echo "shaper: g++ -O2 -std=c++17 -pthread -o /tmp/link_shaper nearo/deploy/link_shaper.cc"
    exit 1
  fi
done

# The pids listening on $1 (tcp when $2 is tcp, udp otherwise). ss -p
# prints pids only for the caller's own processes; the /proc fallback in
# repo_demo_pids covers the rest.
port_pids() {
  local port="$1" proto="${2:-udp}"
  local flag=-uln
  [ "$proto" = "tcp" ] && flag=-tln
  ss "$flag" -p 2>/dev/null | grep -E "[:.]$port[[:space:]]" \
    | grep -oE 'pid=[0-9]+' | cut -d= -f2 | sort -u
}

# Term, wait up to 2 s, then kill. Returns when the process is gone.
stop_pid() {
  local pid="$1"
  kill -TERM "$pid" 2>/dev/null || return 0
  for _ in $(seq 1 20); do
    kill -0 "$pid" 2>/dev/null || return 0
    sleep 0.1
  done
  kill -KILL "$pid" 2>/dev/null
}

# Pids whose executable is one of this checkout's demo binaries or the
# shaper built from it. ss -p cannot always name the owner; the exe
# link never lies.
repo_demo_pids() {
  local pid exe
  for pid in $(pgrep -f 'out/Default/nearo_(lease_server|sender|receiver)|/tmp/link_shaper' 2>/dev/null); do
    exe="$(readlink -f "/proc/$pid/exe" 2>/dev/null)" || continue
    case "$exe" in
      "$ROOT/out/Default/nearo_lease_server"|\
      "$ROOT/out/Default/nearo_sender"|\
      "$ROOT/out/Default/nearo_receiver") echo "$pid";;
      /tmp/link_shaper) echo "$pid";;
    esac
  done
}

# Reaps the leftovers of a previous hard killed run: demo processes of
# this checkout still bound to the demo's ports. Foreign holders of the
# ports are reported and stop the run.
reap_stale() {
  local candidates ports pid
  ports="8787 40000 41024 41088"
  candidates="$( { port_pids 8787 tcp; port_pids 40000 udp; \
                   port_pids 41024 udp; port_pids 41088 udp; } | sort -u)"
  if [ -z "$candidates" ] && [ "$(repo_demo_pids)" = "" ]; then
    return 0
  fi
  for pid in $candidates $(repo_demo_pids); do
    local exe cmdline
    exe="$(readlink -f "/proc/$pid/exe" 2>/dev/null)" || continue
    cmdline="$(tr '\0' ' ' < "/proc/$pid/cmdline" 2>/dev/null)" || continue
    case "$exe" in
      "$ROOT/out/Default/nearo_lease_server")
        echo "reaping stale lease server pid $pid"
        stop_pid "$pid";;
      "$ROOT/out/Default/nearo_sender"|\
      "$ROOT/out/Default/nearo_receiver")
        # An endpoint of this checkout is only ours when it aims at this
        # demo's port block; another checkout's demo uses its own.
        case "$cmdline" in
          *--local_port_base=41024*|*--local_port_base=41088*)
            echo "reaping stale endpoint pid $pid ($exe)"
            stop_pid "$pid";;
          *)
            if ss -tlnp 2>/dev/null | grep -q "pid=$pid,"; then
              echo "port 8787 held by pid $pid ($exe), not ours: stop"
              exit 1
            fi;;
        esac;;
      /tmp/link_shaper)
        case "$cmdline" in
          *--relay_port_base=40000*)
            echo "reaping stale link shaper pid $pid"
            stop_pid "$pid";;
        esac;;
      *)
        if ss -tlnp 2>/dev/null | grep -q "pid=$pid,"; then
          echo "port 8787 held by pid $pid ($exe), not a demo binary: stop"
          exit 1
        fi;;
    esac
  done
  sleep 0.3
  return 0
}

if [ "$NO_REAP" = "0" ]; then
  reap_stale
fi

# The full port block of the demo: the control port, the relay ports and
# the two endpoint port blocks. Anything still listening after the reap
# belongs to someone else.
for port in 8787; do
  if ss -tln 2>/dev/null | grep -q ":$port "; then
    echo "port $port is in use; stop the previous run first"
    exit 1
  fi
done
for port in $(seq 40000 40031) $(seq 41024 41063) $(seq 41088 41127); do
  if ss -uln 2>/dev/null | grep -q ":$port "; then
    echo "udp port $port is in use; stop the previous run first"
    exit 1
  fi
done

SRV=""; SH1=""; SH2=""; RCV=""; SND=""; CPU_SAMPLER=""
cleanup() {
  local pid
  for pid in $SND $RCV $SH1 $SH2 $SRV $CPU_SAMPLER; do
    [ -n "$pid" ] && stop_pid "$pid"
  done
  if tc qdisc show dev lo 2>/dev/null | grep -qE "netem|tbf|htb"; then
    echo "WARNING: a qdisc was left on lo; removing it"
    sudo tc qdisc del dev lo root 2>/dev/null
  fi
}
trap cleanup EXIT INT TERM

mkdir -p "$RUN/log"
if [ ! -f "$RUN/token" ]; then
  head -c 32 /dev/urandom | base64 > "$RUN/token" && chmod 600 "$RUN/token"
fi
if [ ! -f "$RUN/source.y4m" ]; then
  echo "generating $RUN/source.y4m (1280x720@60, 10 s) with ffmpeg"
  ffmpeg -loglevel error -f lavfi -i "testsrc2=size=1280x720:rate=60" \
    -t 10 -pix_fmt yuv420p "$RUN/source.y4m" || exit 1
fi
cat > "$RUN/lease-server.conf" <<CFG
listen = 127.0.0.1
port = 8787
token_file = $RUN/token
log_dir = $RUN/log
relay_enabled = true
relay_listen = 127.0.0.1
relay_port_min = 40000
relay_port_max = 40031
path_quota_kbps = 10000
lease_ttl_ms = 30000
log_level = info
CFG

./out/Default/nearo_lease_server --config="$RUN/lease-server.conf" \
  >"$RUN/server.log" 2>&1 &
SRV=$!
sleep 0.5
curl -s -o /dev/null localhost:8787/healthz || {
  echo "lease server did not come up"; exit 1; }

if [ "$NO_NETEM" = "0" ]; then
  # RTT 200-300 ms: every media datagram crosses its shaper twice
  # (endpoint->relay, relay->endpoint), so the one way tiers are half
  # the target RTT and the per crossing loss is 1 - sqrt(1 - 0.20).
  /tmp/link_shaper --bind_ip=127.0.0.2 --client_ip=127.0.0.1 \
    --client_port_base=41024 --relay_port_base=40000 --paths=$WANT \
    --tiers=50,62,75 --loss=0.105 --seed=11 >"$RUN/shaper-s.log" 2>&1 &
  SH1=$!
  /tmp/link_shaper --bind_ip=127.0.0.3 --client_ip=127.0.0.1 \
    --client_port_base=41088 --relay_port_base=40000 --paths=$WANT \
    --tiers=50,62,75 --loss=0.105 --seed=22 >"$RUN/shaper-r.log" 2>&1 &
  SH2=$!
  sleep 0.5
fi

TOKEN=$(cat "$RUN/token")
MS=$((DURATION * 1000))
./out/Default/nearo_receiver --session="$SESSION" --server=127.0.0.1 \
  --server_port=8787 --token="$TOKEN" --duration_ms=$MS \
  --local_port_base=41088 --remote_ip=127.0.0.3 --want=$WANT \
  --dump="$RUN/recv.y4m" --dump_fps=5 --report="$RUN/receiver.json" \
  --stats_interval_ms=1000 >"$RUN/receiver.out" 2>&1 &
RCV=$!
sleep 1
./out/Default/nearo_sender --session="$SESSION" --server=127.0.0.1 \
  --server_port=8787 --token="$TOKEN" --source="$RUN/source.y4m" \
  --duration_ms=$MS --local_port_base=41024 --remote_ip=127.0.0.2 \
  --want=$WANT --fps=$FPS --report="$RUN/sender.json" \
  --stats_interval_ms=1000 >"$RUN/sender.out" 2>&1 &
SND=$!
echo "$SRV $SH1 $SH2 $RCV $SND" > "$RUN/pids"
echo "running for ${DURATION}s (receiver=$RCV sender=$SND) ..."

# The five processes' cpu time, one cumulative sample a second (plus the
# load the machine carried), for the cpu ceiling question of the
# acceptance: raw clock ticks of /proc/<pid>/stat fields 14+15.
CLK=$(getconf CLK_TCK)
(
  echo "t_s,srv_ticks,sh1_ticks,sh2_ticks,rcv_ticks,snd_ticks,load1" \
    > "$RUN/cpu.csv"
  t=0
  while kill -0 "$SRV" 2>/dev/null; do
    read_cpu() {
      awk '{print $14+$15}' "/proc/$1/stat" 2>/dev/null || echo "-1"
    }
    load1=$(cut -d' ' -f1 /proc/loadavg 2>/dev/null)
    echo "$t,$(read_cpu $SRV),$(read_cpu $SH1),$(read_cpu $SH2),"\
"$(read_cpu $RCV),$(read_cpu $SND),$load1" >> "$RUN/cpu.csv"
    t=$((t + 1))
    sleep 1
  done
) &
CPU_SAMPLER=$!
echo "nproc=$(nproc) clk_tck=$CLK" > "$RUN/host.txt"

wait $RCV $SND 2>/dev/null

# The control plane's own counters, read while the server can still
# answer: the summary's lease counts come from here, not from scraping
# the access log after the fact.
curl -s -H "Authorization: Bearer $TOKEN" localhost:8787/v1/stats \
  > "$RUN/server-stats.json"

# Nothing of this run needs the server or the shapers any more; stop
# them before the report so the report sees final state everywhere.
for pid in $SH1 $SH2 $SRV; do
  [ -n "$pid" ] && stop_pid "$pid"
done
SH1=""; SH2=""; SRV=""

python3 nearo/deploy/make_demo_report.py \
  --run_dir "$RUN" --want "$WANT" \
  --steady_from_s 10 --fps_floor 50 || true
echo "reports: $RUN/receiver.json $RUN/sender.json"
