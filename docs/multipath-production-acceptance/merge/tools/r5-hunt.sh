#!/bin/bash
# r5-hunt.sh - repeat the demo at the round-5 tip and keep every run's JSON
# reports, so the first failing run's reports survive (demo.sh reuses
# /tmp/nearo-demo and overwrites them on the next run).
#
# Stops at the first FAIL, or after MAX runs.   Log: /tmp/acc-r5-hunt/run.log
# Last line: HUNT_DONE_FAIL | HUNT_DONE_PASS | HUNT_FAILED
set -u
SRC="$HOME/webrtc-accept/src"
OUT=/tmp/acc-r5-hunt
MAX=25
mkdir -p "$OUT"
LOG="$OUT/run.log"
exec >>"$LOG" 2>&1

log() { echo "[$(date -u +%m-%d\ %H:%M:%S)] $*"; }
load1() { awk '{print $1}' /proc/loadavg; }

wait_quiet() {
  local n=0
  local ok=0
  ok=$(load1 | awk '{print ($1 <= 0.40) ? 1 : 0}')
  while [ "$ok" != "1" ]; do
    n=$((n + 1))
    if [ "$n" -ge 90 ]; then
      log "wait_quiet: gave up after 15 min, load1=$(load1)"
      return 1
    fi
    sleep 10
    ok=$(load1 | awk '{print ($1 <= 0.40) ? 1 : 0}')
  done
  return 0
}

cd "$SRC" || { echo HUNT_FAILED; exit 1; }
log "start head=$(git rev-parse --short HEAD) $(uptime)"
verdict=""
for i in $(seq 1 "$MAX"); do
  wait_quiet || { echo HUNT_FAILED; exit 1; }
  log "demo $i start load1=$(load1)"
  bash nearo/deploy/demo.sh >"$OUT/demo-$i.log" 2>&1
  rc=$?
  mkdir -p "$OUT/run-$i"
  cp /tmp/nearo-demo/*.json "$OUT/run-$i/" 2>/dev/null
  verdict=$(/usr/bin/grep -E '^VERDICT' "$OUT/demo-$i.log" | head -1)
  log "demo $i rc=$rc ${verdict}"
  case "$verdict" in
    *FAIL*)
      log "first FAIL at run $i; its JSON reports are kept in run-$i"
      echo HUNT_DONE_FAIL
      exit 0
      ;;
  esac
done
log "no FAIL in $MAX runs"
echo HUNT_DONE_PASS
