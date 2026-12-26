#!/bin/bash
# merge-matrix.sh - the 60 fps matrix only, before/after of the productionization
# merge, on one machine with the first round's exact command.
# (merge-compare.sh already measured unit tests and the 8 scenarios; its matrix
# runs failed because the harness does not create nested out dirs.)
#
#   before = m150_release tip                (4cf11e407ead…)
#   after  = the merge commit of rounds 1-5  (47a510ad30…)
#
# /workspace is checked out to each commit in turn, then put back on its branch
# and rebuilt. Log: /tmp/merge-compare/matrix.log   last line MATRIX_DONE | MATRIX_FAILED
set -u
SRC=/workspace
OUT=/tmp/merge-compare
BASE=4cf11e407ead6620afc7e97296befbe34a837167
MERGE=47a510ad3089746a6f8c7e081ad586d3e750ea41
BRANCH=cursor/nearo-production-5336
SEEDS="7 42 1234"
LOSSES="0.20 0.0"

LOG="$OUT/matrix.log"
exec >>"$LOG" 2>&1
log() { echo "[$(date -u +%m-%d\ %H:%M:%S)] $*"; }
BUILD_RC=1

build() {
  local short
  short=$(git -C "$SRC" rev-parse --short HEAD)
  (cd "$SRC" && python3 third_party/depot_tools/ninja.py -C out/Default multipath_e2e_harness) >"$OUT/build-matrix-$short.log" 2>&1
  BUILD_RC=$?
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
  echo MATRIX_FAILED
  exit 1
}

matrix() {
  local tag="$1" s l dir
  for s in $SEEDS; do
    for l in $LOSSES; do
      dir="f60-l$l-s$s"
      mkdir -p "$OUT/$tag/sim/$dir"
      (cd "$SRC" && out/Default/multipath_e2e_harness --out_dir="$OUT/$tag/sim/$dir" --seed="$s" --fps=60 --loss="$l" \
          --duration_ms=30000 --no_direct --relay_rtt_ms=200:300 loss20) >"$OUT/$tag/sim-$dir.log" 2>&1
      log "$tag matrix $dir rc=$?"
    done
  done
}

summarize() {
  local tag="$1" f
  for f in "$OUT/$tag"/sim/*/loss20.json; do
    [ -f "$f" ] || continue
    printf '%s: ' "$(basename "$(dirname "$f")")"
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

cd "$SRC" || { echo MATRIX_FAILED; exit 1; }
[ -z "$(git -C "$SRC" status --porcelain)" ] || { log "the working tree is not clean"; echo MATRIX_FAILED; exit 1; }
[ "$(git -C "$SRC" rev-parse --abbrev-ref HEAD)" = "$BRANCH" ] || { log "not on $BRANCH"; echo MATRIX_FAILED; exit 1; }
log "start $(uptime)"

git -C "$SRC" checkout -q --detach "$BASE" || fail "checkout baseline"
build || fail "build baseline"
matrix before

git -C "$SRC" checkout -q --detach "$MERGE" || fail "checkout merge commit"
build || fail "build merge commit"
matrix after

summarize before >"$OUT/before/sim-summary.txt" 2>&1
summarize after >"$OUT/after/sim-summary.txt" 2>&1

put_back
log "END"
echo MATRIX_DONE
