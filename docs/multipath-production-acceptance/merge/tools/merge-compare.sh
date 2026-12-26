#!/bin/bash
# merge-compare.sh - before/after of the productionization merge, measured on one
# machine with the same commands: unit tests, the 8 acceptance scenarios, and the
# 60 fps matrix the first round used.
#
#   before = m150_release tip                        (4cf11e407ead…)
#   after  = the merge commit of rounds 1-5          (47a510ad30…)
#
# /workspace is checked out to each commit in turn, then put back on its branch
# and rebuilt. No other process on the machine is touched.
# Log: /tmp/merge-compare/run.log   last line COMPARE_DONE | COMPARE_FAILED
set -u
SRC=/workspace
OUT=/tmp/merge-compare
BASE=4cf11e407ead6620afc7e97296befbe34a837167
MERGE=47a510ad3089746a6f8c7e081ad586d3e750ea41
BRANCH=cursor/nearo-production-5336
SCENARIOS="sweep loss20 direct_blackhole shared_uplink manual_1080p vp8 av1 real_time"
SEEDS="7 42 1234"
LOSSES="0.20 0.0"
export GIT_TERMINAL_PROMPT=0

mkdir -p "$OUT"
LOG="$OUT/run.log"
exec >>"$LOG" 2>&1

log() { echo "[$(date -u +%m-%d\ %H:%M:%S)] $*"; }
BUILD_RC=1

build() {
  local short
  short=$(git -C "$SRC" rev-parse --short HEAD)
  log "build at $short: multipath_unittests multipath_e2e_harness $*"
  (cd "$SRC" && python3 third_party/depot_tools/ninja.py -C out/Default multipath_unittests multipath_e2e_harness "$@") >"$OUT/build-$short.log" 2>&1
  BUILD_RC=$?
  tail -2 "$OUT/build-$short.log"
  log "build at $short rc=$BUILD_RC"
  return $BUILD_RC
}

put_back() {
  log "putting /workspace back on $BRANCH"
  git -C "$SRC" checkout -q "$BRANCH"
  build
  log "RESTORED head=$(git -C "$SRC" rev-parse --abbrev-ref HEAD)@$(git -C "$SRC" rev-parse --short HEAD) build_rc=$BUILD_RC dirty=$(git -C "$SRC" status --short | wc -l)"
}

fail() {
  log "FAILED: $*"
  put_back
  echo COMPARE_FAILED
  exit 1
}

unit_tests() {
  local tag="$1"
  out/Default/multipath_unittests >"$OUT/$tag/unittests-multipath.log" 2>&1
  log "$tag multipath_unittests rc=$?"
  if [ "$2" = yes ]; then
    out/Default/nearo_lease_server_unittest >"$OUT/$tag/unittests-lease.log" 2>&1
    log "$tag nearo_lease_server_unittest rc=$?"
  else
    echo "this commit has no lease server unit test target" >"$OUT/$tag/unittests-lease.log"
  fi
}

measure() {
  local tag="$1" sha="$2" lease="$3" sc s l dir
  mkdir -p "$OUT/$tag"
  git -C "$SRC" checkout -q --detach "$sha" || fail "$tag: checkout $sha"
  cd "$SRC" || fail "cd $SRC"
  if [ "$lease" = yes ]; then
    build nearo_lease_server_unittest || fail "$tag: build"
  else
    build || fail "$tag: build"
  fi
  unit_tests "$tag" "$lease"
  for sc in $SCENARIOS; do
    out/Default/multipath_e2e_harness --out_dir="$OUT/$tag/e2e" --seed=7 "$sc" >"$OUT/$tag/e2e-$sc.log" 2>&1
    log "$tag scenario $sc rc=$?"
  done
  for s in $SEEDS; do
    for l in $LOSSES; do
      dir="f60-l$l-s$s"
      out/Default/multipath_e2e_harness --out_dir="$OUT/$tag/sim/$dir" --seed="$s" --fps=60 --loss="$l" \
        --duration_ms=30000 --no_direct --relay_rtt_ms=200:300 loss20 >"$OUT/$tag/sim-$dir.log" 2>&1
      log "$tag matrix $dir rc=$?"
    done
  done
}

# the same query the first round's plan used, made safe for fields a commit may not have
summarize() {
  local tag="$1" f name
  for f in "$OUT/$tag"/sim/*/loss20.json; do
    [ -f "$f" ] || continue
    name=$(basename "$(dirname "$f")")
    printf '%s: ' "$name"
    jq -c '[.timeline[]|select(.time_ms>=10000)]
           | {fps_mean:((map(.display_fps_1s)|add/length)*100|round/100),
              rung_min:(map(.policy_fps)|min),
              below50:(map(select(.policy_fps != null and .policy_fps<50))|length),
              n:length,
              usable_mean:((map(.policy_usable_kbps // 0)|add/length)|floor),
              res:(.[-1].resolution // null)}' "$f"
  done
  f=$(ls "$OUT/$tag"/sim/*/loss20.json 2>/dev/null | head -1)
  [ -n "$f" ] && echo "timeline sample keys: $(jq -c '.timeline[0]|keys' "$f")"
}

cd "$SRC" || { echo COMPARE_FAILED; exit 1; }
[ -z "$(git -C "$SRC" status --porcelain)" ] || { log "the working tree is not clean"; echo COMPARE_FAILED; exit 1; }
[ "$(git -C "$SRC" rev-parse --abbrev-ref HEAD)" = "$BRANCH" ] || { log "not on $BRANCH"; echo COMPARE_FAILED; exit 1; }
git -C "$SRC" cat-file -e "$BASE^{commit}" || { log "baseline commit is missing"; echo COMPARE_FAILED; exit 1; }
if ! git -C "$SRC" cat-file -e "$MERGE^{commit}" 2>/dev/null; then
  git -C "$SRC" fetch -q https://github.com:443/dyyz1993/nearo-webrtc.git pr/production-merge || fail "fetch pr/production-merge"
fi
git -C "$SRC" cat-file -e "$MERGE^{commit}" || fail "merge commit is missing after the fetch"
log "start $(uptime)"

measure before "$BASE" no
measure after "$MERGE" yes

summarize before >"$OUT/before/sim-summary.txt" 2>&1
summarize after >"$OUT/after/sim-summary.txt" 2>&1

put_back
log "END"
echo COMPARE_DONE
