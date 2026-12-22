# Nearo multipath — 60 fps and loss sweep report

Open [`report-60fps.html`](report-60fps.html) in a browser. It is a single
self-contained file: all charts are inline SVG, no external files or
libraries, same page style as the main deliverable report
([`docs/multipath-report/`](../multipath-report/)).

## What it covers

The acceptance coverage of the `loss20` scenario shape (24 s, no shared
bottleneck, 20 relay candidates, up to 10 active paths, seed 7) extended to
a loss ladder and a second capture frame rate:

| Run set | Flags |
|---|---|
| 30 fps ladder | `--loss=<0 .. 0.5>` over 0/5/10/15/20/30/40/50% |
| 60 fps ladder | `--fps=60 --loss=<0 .. 0.5>` over the same ladder |
| 60 fps sweep | `--fps=60 sweep` (1080p → 1440p → 4k → 1080p) |
| 30 fps sweep | `sweep` (the 30 fps comparison point) |
| raised RTT ceiling | `--fps=30 --max_rtt_ms=500 --loss=<0 .. 0.5>` |

`--max_rtt_ms` is a harness flag added for this report: when set, the relay
candidate RTTs spread over the whole 40..N ms range (same three tier shape,
far tier scaled so at least one candidate sits at N) instead of the fixed
40-219 ms band. Unset, the behaviour is bit-identical to before.

## Headline numbers

| | highest loss survived (every check passing) | at the top of the ladder (50% loss) |
|---|---|---|
| 30 fps | 40% loss (80.7% displayed — just above the bar) | 10.7% displayed |
| 60 fps | 30% loss (97.1% displayed) | 4.0% displayed |
| 30 fps, `--max_rtt_ms=500` | 40% loss (95.2% displayed) | 8.3% displayed |

60 fps holds the 80% display bar to 30% loss but falls off a cliff between
30% and 40% (29.0% displayed at 40%): at 60 fps a recovery outage costs
twice as many frames, and the display share drops faster once the erasure
design is overwhelmed. 30 fps rides the bar at 40% with only 0.7 points of
margin. Both fail `display_follows_encode` at 50% loss. Thresholds are the
unchanged acceptance ones; nothing was tuned to move these numbers.

## Harness defects found and fixed while building this

- `capture_to_display_ms` was `-1` for every frame, so every reported
  latency (phases, summary, JSON) read 0: the capture source matched the
  receiver's RTP timestamps against its own 90 kHz stamps, but the send
  pipeline stamps streams with a random start offset
  (`RTPSender::timestamp_offset_`) and rebuilds video RTP timestamps from
  whole-millisecond NTP times in `VideoStreamEncoder::OnFrame`. The source
  now learns the constant offset from the displayed-frame stamps
  (`ScreenCaptureSource::AlignWireTimestamps`) and resolves every frame.
  Frame counts are bit-identical before/after the fix, so earlier results
  stay comparable.
- The receiver decoder stats (`frames_decoded_receiver`,
  `freeze_count_receiver`, ...) were collected but never written to the
  JSON; `ToJson` now includes them.
- The JSON report also gained the run configuration (`fps`, `duration_ms`,
  `loss_ratio`, `max_rtt_ms`) so a directory of runs can be grouped by
  what it actually was.

## Observations for transport follow-up (not changed here)

- Display latency at 60 fps and 0% loss sits at ~495 ms while the same run
  at 30 fps sits at ~77 ms, and latency is non-monotonic in loss (60 fps:
  317 ms at 5%, 915 ms at 10%, 307 ms at 20%). The measurement is verified
  (every frame resolves, exact anchor at 0% loss, sender queue empty), so
  this is the session's own buffering/pacing choice — worth a look from the
  transport side.
- Raising the candidate RTT ceiling to 500 ms leaves selection, path count
  and fps essentially unchanged (selection RTT span 24 → 78 ms, still 10
  active paths, 29.9 fps) and improves the 40%-loss point substantially
  (80.7% → 95.2% displayed); the wider candidate pool gives the selector
  more paths that behave differently under loss.

## Regenerating

From the repository root:

```
autoninja -C out/Default multipath_e2e_harness
modules/multipath/testing/run_deliverables.sh          # main report (out/deliverables)
python3 modules/multipath/testing/make_report_60fps.py \
    --raw-dir out/60fps-sweep/raw --out out/60fps-sweep/report-60fps.html
```

The runs behind this copy live in `raw/` (26 runs, JSON report and text
summary each). Every number in the report traces back to one of them.

## Limitations

- Single seed (7), single scenario shape per ladder point. The acceptance
  suite stays the source of truth for pass/fail; this report maps where the
  bar sits.
- The 60 fps ladder uses the default resolution policy, so the encoder
  chooses resolutions per bandwidth; no `--fixed` pinning.
- Latency at the ladder's top end (50% loss) is measured over very few
  displayed frames (57 at 60 fps), so treat those latency numbers as order
  of magnitude only.
