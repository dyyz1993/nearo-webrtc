#!/usr/bin/env bash
# Run the three multipath comparison groups x four scenarios, convert the
# group-D frame dumps to MP4, and build the self-contained HTML report.
#
#   groupD  Nearo multipath   : default behaviour (20 relay candidates,
#                               up to 10 active paths), plus --dump=10
#                               so the decoded displayed frames land in a
#                               Y4M we convert to MP4.
#   groupC  single optimized  : --relays=1 --no_augment
#   groupA  stock single path : --relays=1 --no_augment --no_direct
#                               (--relays=0 is not supported; the harness
#                               clamps --relays to [1, 100], so the direct
#                               path is removed instead to get a genuinely
#                               minimal single-path run.)
#
# Groups B (LiveKit) is intentionally out of scope and not directly
# comparable; the report says so.
#
# Duration: the per-scenario defaults are used (loss20 24 s, sweep 24 s,
# direct_blackhole 20 s, shared_uplink 20 s); no --duration_ms is passed,
# so the sweep's phase script stays aligned with its events.
#
# Env overrides: HARNESS, OUT, SEED.
#
# Exit code: 0 all runs produced JSON and every group-D check passed;
# 2 a JSON is missing; 3 a group-D acceptance check failed (thresholds are
# never lowered).  The report is always written.

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
HARNESS="${HARNESS:-$ROOT/out/Default/multipath_e2e_harness}"
OUT="${OUT:-$ROOT/out/deliverables}"
SEED="${SEED:-7}"
MAKE_REPORT="$ROOT/modules/multipath/testing/make_report.py"

RAW="$OUT/raw"
VIDEO="$OUT/video"
REPORT="$OUT/report.html"

RUN_GROUPS=(groupD groupC groupA)
SCENARIOS=(loss20 sweep direct_blackhole shared_uplink)
declare -A GROUP_FLAGS=(
  [groupD]=""
  [groupC]="--relays=1 --no_augment"
  [groupA]="--relays=1 --no_augment --no_direct"
)

fail() { echo "run_deliverables: $*" >&2; exit 2; }

[ -x "$HARNESS" ] || fail "harness not found or not executable: $HARNESS
(build it first: autoninja -C out/Default multipath_e2e_harness)"
[ -f "$MAKE_REPORT" ] || fail "report generator not found: $MAKE_REPORT"
command -v python3 >/dev/null || fail "python3 not on PATH"
command -v ffmpeg  >/dev/null || fail "ffmpeg not on PATH"

mkdir -p "$RAW" "$VIDEO"

# Record how the runs were made, for the report's provenance section.
{
  echo "{"
  echo "  \"seed\": $SEED,"
  echo "  \"duration_policy\": \"scenario defaults (loss20 24 s, sweep 24 s, direct_blackhole 20 s, shared_uplink 20 s); no --duration_ms passed\","
  echo "  \"groups\": {"
  for i in "${!RUN_GROUPS[@]}"; do
    g="${RUN_GROUPS[$i]}"
    desc=""
    if [ "$g" = groupD ]; then
      desc="Nearo multipath, default 20 relays (up to 10 active), --dump=10"
    elif [ "$g" = groupC ]; then
      desc="single optimized path, 1 standby relay"
    elif [ "$g" = groupA ]; then
      desc="stock single path, 1 relay, no direct path"
    fi
    comma=","
    if [ $((i + 1)) -eq ${#RUN_GROUPS[@]} ]; then comma=""; fi
    printf '    "%s": {"flags": "%s", "command": "multipath_e2e_harness --out_dir=<raw>/%s/<scenario> --seed=%s %s <scenario>", "note": "%s"}%s\n' \
      "$g" "${GROUP_FLAGS[$g]}" "$g" "$SEED" "${GROUP_FLAGS[$g]}" "$desc" "$comma"
  done
  echo "  }"
  echo "}"
} > "$RAW/run_config.json"

echo "== 1. runs: ${#RUN_GROUPS[@]} groups x ${#SCENARIOS[@]} scenarios =="
missing_json=0
for group in "${RUN_GROUPS[@]}"; do
  for scenario in "${SCENARIOS[@]}"; do
    dir="$RAW/$group/$scenario"
    mkdir -p "$dir"
    flags="${GROUP_FLAGS[$group]}"
    if [ "$group" = groupD ]; then flags="$flags --dump=10"; fi
    # shellcheck disable=SC2086
    cmd_extra="--seed=$SEED"
    set +e
    "$HARNESS" --out_dir="$dir" "$cmd_extra" $flags "$scenario" \
      > "$dir/run.log" 2>&1
    rc=$?
    set -e
    echo "$rc" > "$dir/exit_code"
    if [ ! -s "$dir/$scenario.json" ]; then
      echo "  MISSING json: $group/$scenario (exit $rc), see $dir/run.log" >&2
      missing_json=1
      continue
    fi
    checks=$(grep -m1 -o "checks: [0-9]* of [0-9]* passed" \
      "$dir/$scenario.txt" 2>/dev/null || echo "checks: ? (? see run.log)")
    printf '  %-8s %-16s exit %d  %s\n' "$group" "$scenario" "$rc" "$checks"
  done
done
[ "$missing_json" -eq 0 ] || fail "some runs produced no JSON report"

echo "== 2. videos: group-D Y4M dumps -> MP4 (libx264, yuv420p, crf 23) =="
for scenario in "${SCENARIOS[@]}"; do
  y4m="$RAW/groupD/$scenario/$scenario.y4m"
  mp4="$VIDEO/$scenario.mp4"
  [ -s "$y4m" ] || fail "frame dump missing or empty: $y4m (was the groupD run made with --dump=10?)"
  ffmpeg -y -hide_banner -loglevel error -i "$y4m" \
    -c:v libx264 -pix_fmt yuv420p -crf 23 -preset veryfast \
    -movflags +faststart "$mp4"
  [ -s "$mp4" ] || fail "ffmpeg produced no output: $mp4"
  printf '  %-16s %8s KB\n' "$scenario.mp4" \
    "$(( $(stat -c%s "$mp4") / 1024 ))"
done

echo "== 3. report =="
set +e
python3 -I "$MAKE_REPORT" --raw-dir "$RAW" --out "$REPORT" --video-rel video
report_rc=$?
set -e

echo
echo "== deliverables =="
printf '  %-40s %10s\n' "$REPORT" "$(du -h "$REPORT" | cut -f1)"
for scenario in "${SCENARIOS[@]}"; do
  printf '  %-40s %10s\n' "$VIDEO/$scenario.mp4" \
    "$(du -h "$VIDEO/$scenario.mp4" | cut -f1)"
done
n_json=$(find "$RAW" -name '*.json' ! -name 'run_config.json' | wc -l)
n_mp4=$(find "$VIDEO" -name '*.mp4' | wc -l)
printf '  %-40s %10s\n' "$RAW (json reports)" "$n_json"
printf '  %-40s %10s\n' "$RAW (y4m dumps, regenerable)" \
  "$(find "$RAW" -name '*.y4m' | wc -l)"

case $report_rc in
  0) echo "OK: all runs present, every group-D check passed." ;;
  2) echo "FAIL: missing run JSON(s) - see warnings above." >&2 ;;
  3) echo "FAIL: group-D failed at least one acceptance check - see REQUIRED-GROUP lines above; thresholds were not modified." >&2 ;;
  *) echo "FAIL: report generator exited $report_rc." >&2 ;;
esac
exit "$report_rc"
