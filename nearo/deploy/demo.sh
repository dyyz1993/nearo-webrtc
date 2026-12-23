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
# The run leaves no kernel state behind: the shaper is a user space
# process, and the script verifies lo carries no qdiscs on exit.
set -u
DURATION=35
WANT=10
FPS=60
SESSION=demo
RUN=/tmp/nearo-demo
NO_NETEM=0
while [ $# -gt 0 ]; do
  case "$1" in
    --duration) DURATION="$2"; shift 2;;
    --want) WANT="$2"; shift 2;;
    --fps) FPS="$2"; shift 2;;
    --session) SESSION="$2"; shift 2;;
    --no-netem) NO_NETEM=1; shift;;
    --run-dir) RUN="$2"; shift 2;;
    *) echo "unknown arg $1"; exit 2;;
  esac
done

cd "$(dirname "$0")/../.." || exit 1
for bin in out/Default/nearo_lease_server out/Default/nearo_sender \
           out/Default/nearo_receiver /tmp/link_shaper; do
  if [ ! -x "$bin" ]; then
    echo "missing $bin"
    echo "build: autoninja -C out/Default nearo_lease_server nearo_sender nearo_receiver"
    echo "shaper: g++ -O2 -std=c++17 -pthread -o /tmp/link_shaper nearo/deploy/link_shaper.cc"
    exit 1
  fi
done
for port in 8787 41024 41088; do
  if ss -uln 2>/dev/null | grep -q ":$port " || ss -tln 2>/dev/null | grep -q ":$port "; then
    echo "port $port is in use; stop the previous run first"
    exit 1
  fi
done

cleanup() {
  for pid in $SRV $SH1 $SH2 $RCV $SND; do
    [ -n "${pid:-}" ] && kill "$pid" 2>/dev/null
  done
  sleep 0.5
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
echo "running for ${DURATION}s (receiver=$RCV sender=$SND) ..."
wait $RCV $SND 2>/dev/null

python3 nearo/deploy/make_demo_report.py \
  --receiver "$RUN/receiver.json" --sender "$RUN/sender.json" \
  --server "$RUN/log" || true
echo "reports: $RUN/receiver.json $RUN/sender.json"
