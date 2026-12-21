# Nearo multipath deliverable report

Open [`index.html`](index.html) in a browser. It is a single self-contained
file: all charts are inline SVG and the four decoded-frame clips are embedded
as data URIs, so it works offline with no sibling files.

## Downloadable bundle

A packaged copy with the 1080p clips and the raw harness data is attached to
the [`nearo-multipath-v1`](https://github.com/dyyz1993/nearo-webrtc/releases/tag/nearo-multipath-v1)
release:

```
https://github.com/dyyz1993/nearo-webrtc/releases/download/nearo-multipath-v1/nearo-deliverables.zip
```

It holds the standalone report, 1920x1080 30fps versions of the four clips,
the lower-bitrate clips the report embeds, and `raw-data/` with the twelve
harness JSON reports the charts are built from. The bundle is a release asset
rather than a committed file so the 30 MB does not sit in the repository
history.

## What it covers

Three groups over four scenarios at seed 7:

| Group | Configuration |
|---|---|
| D — Nearo multipath | 20 relay candidates, up to 10 active paths, FEC/parity |
| C — single optimized path | `--relays=1 --no_augment` |
| A — stock single path | `--relays=1 --no_augment --no_direct` |

Group B (LiveKit) is deliberately out of scope. A different production stack
running on the same simulated path network would mix implementation
differences into a comparison meant to isolate the multipath variable.

## Headline numbers

| Scenario | Metric | D | C | A |
|---|---|---|---|---|
| `loss20` | frames displayed | 98.9% | 93.8% | 83.2% |
| `loss20` | display fps | 29.7 | 15.7 | 11.0 |
| `loss20` | final resolution | 1440p | 1080p | 1080p |
| `loss20` | first frame | 0.44 s | 2.40 s | 1.38 s |
| `sweep` | checks | 7/7 | 5/7 | 5/7 |

The single-path groups never reach 1440p or 4K in `sweep`, which is exactly
what the two failing switch checks record.

## Regenerating

From the repository root:

```
modules/multipath/testing/run_deliverables.sh
```

That runs the three groups, converts the group D frame dumps to MP4, and calls
`make_report.py` to rebuild the HTML. Output lands in `out/deliverables/`,
which is git-ignored; `docs/multipath-report/` holds the copy that ships with
the repository.

## Raw data

`raw/<group>/<scenario>/<scenario>.json` are the harness reports the charts are
built from, kept so every number above can be traced back to a run.

## Limitations

- Groups A and C are flag combinations of this transport, not a separately
  built unmodified libwebrtc. They show what the transport does with one path,
  not what stock WebRTC does.
- The embedded clips are 640x360 re-encodes of the decoded frames. They are
  adequate for judging continuity and resolution changes, not detail fidelity.
- Charts come from a single seed (7). Cross-seed variance is covered by
  `multipath_unittests`, not by this report.
