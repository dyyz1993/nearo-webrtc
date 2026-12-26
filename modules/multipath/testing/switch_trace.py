#!/usr/bin/env python3
#  Copyright (c) 2026 The WebRTC project authors. All Rights Reserved.
#
#  Use of this source code is governed by a BSD-style license
#  that can be found in the LICENSE file in the root of the source
#  tree.  An additional intellectual property grant can be found
#  in the file PATENTS in the root of the source tree.
"""Per switch check attribution: which wait on the chain ate the latency.

Reads the JSON reports of a harness out dir (one or more `<scenario>.json`)
and prints, per switch check, the chain the display had to walk:

  hold      the health hold stretches the check window covers, and which of
            the four recovery bars kept resetting (decode ratio, incomplete
            frames, health share, window size) while it was on
  estimate  first time after the change the policy usable bandwidth reached
            the rung's requirement and held it for 3 samples
  budget    first time the filtered media budget crossed the rung's need
  verdict   the quality_changes entry that took the rung
  display   the switch check's own reached_at

Needs the M7-0 report additions (policy_health_hold in the timeline,
quality_changes, estimate_counters); reports from older builds print the
rows they can.

Usage:
  python3 modules/multipath/testing/switch_trace.py <out_dir> [scenario ...]
"""

import json
import os
import sys

# Media budget (post overhead, 80% share) each rung needs at 30 fps, and the
# usable bandwidth that corresponds to (need / 0.8).
NEED_KBPS = {"720p": 3000, "1080p": 4500, "1440p": 12000, "4k": 25000}


def NeedUsable(rung, fps):
    if fps <= 0:
        fps = 30
    return int(NEED_KBPS[rung] * max(1, fps) / 30 / 0.80)


def FpsOf(sample):
    return sample.get("policy_fps") or 30


def HoldIntervals(timeline):
    """Contiguous stretches where policy_health_hold is on."""
    spans = []
    start = None
    prev_t = None
    for s in timeline:
        on = bool(s.get("policy_health_hold"))
        if on and start is None:
            start = s["time_ms"]
        elif not on and start is not None:
            spans.append((start, prev_t))
            start = None
        prev_t = s["time_ms"]
    if start is not None:
        spans.append((start, prev_t))
    return spans


def HoldBlockers(timeline, lo, hi):
    """Inside [lo, hi], per 100 ms sample, which recovery bar failed."""
    bars = {
        "decode<0.90": lambda s: s.get("receive_decode_ratio", -1) >= 0
        and s["receive_decode_ratio"] < 0.90,
        "incomplete>1": lambda s: s.get("receive_incomplete", 0) > 1,
        "health<0.90": lambda s: s.get("receive_health", -1) >= 0
        and s["receive_health"] < 0.90,
        "window<20": lambda s: s.get("receive_window_frames", 0) < 20,
    }
    counts = {name: 0 for name in bars}
    samples = 0
    quiet = 0
    probe_peak = 0
    for s in timeline:
        if s["time_ms"] < lo or s["time_ms"] > hi:
            continue
        samples += 1
        probe_peak = max(probe_peak, s.get("probe_kbps_1s", 0))
        failed = [name for name, fn in bars.items() if fn(s)]
        if not failed:
            quiet += 1
        for name in failed:
            counts[name] += 1
    return samples, quiet, counts, probe_peak


def FirstSustained(timeline, after_ms, need_usable, samples_needed=3):
    """First time after `after_ms` where usable >= need for `samples_needed`
    consecutive timeline samples."""
    run = 0
    for s in timeline:
        if s["time_ms"] < after_ms:
            continue
        if s.get("policy_usable_kbps", 0) >= need_usable:
            run += 1
            if run >= samples_needed:
                return s["time_ms"] - (samples_needed - 1) * 100
        else:
            run = 0
    return None


def FirstBudgetCross(timeline, after_ms, need_media):
    for s in timeline:
        if s["time_ms"] < after_ms:
            continue
        if s.get("policy_budget_kbps", 0) >= need_media:
            return s["time_ms"]
    return None


def TraceScenario(path):
    with open(path) as f:
        r = json.load(f)
    name = r.get("scenario", os.path.basename(path))
    tl = r.get("timeline", [])
    print(f"=== {name} ({r.get('codec')}) ===")
    for check in r.get("switch_checks", []):
        at = check["change_at_ms"]
        exp = check["expected"]
        need_usable = NeedUsable(exp, FpsOf(tl[0]) if tl else 30)
        need_media = NEED_KBPS[exp]
        est = FirstSustained(tl, at, need_usable)
        bud = FirstBudgetCross(tl, at, need_media)
        verdict = None
        for qc in r.get("quality_changes", []):
            if qc["at_ms"] >= at and qc["to"] == exp:
                verdict = qc["at_ms"]
                break
        shown = check.get("reached_at_ms", -1)
        line = [f"{check['label']} expect {exp} at {at}"]
        line.append(
            "usable>= %dk %s" % (need_usable, est if est is not None else "never"))
        line.append(
            "budget>= %dk %s" % (need_media, bud if bud is not None else "never"))
        line.append("verdict %s" % (verdict if verdict is not None else "never"))
        line.append("shown %s (%s ms)"
                    % (shown, check.get("latency_ms", -1)))
        print("  " + " | ".join(line))

    holds = HoldIntervals(tl)
    if holds:
        print("  health hold stretches:")
        for lo, hi in holds:
            samples, quiet, counts, probe = HoldBlockers(tl, lo, hi)
            reasons = ", ".join("%s x%d" % (k, v)
                                for k, v in counts.items() if v)
            print("    %d-%d ms (%d samples, %d clean)%s%s"
                  % (lo, hi, samples, quiet,
                     " reset by: " + reasons if reasons else "",
                     " probe peak %dk" % probe if probe else ""))

    counters = r.get("estimate_counters")
    if counters:
        keep = ("cap_writes_saturated", "cap_writes_delivery",
                "cap_keeps_quiet_merge", "group_probes_carried",
                "group_probes_failed", "group_probes_unissued",
                "group_probes_refused", "cap_writes_refused_reask",
                "probe_burst_exemptions", "demand_cap_waits", "dissolves")
        print("  estimate counters: " + ", ".join(
            "%s=%d" % (k, counters[k]) for k in keep if k in counters))
    wire = r.get("wire_stats")
    if wire:
        dropped = sum(w.get("a_to_b_queue_dropped", 0) for w in wire)
        lost = sum(w.get("a_to_b_lost", 0) for w in wire)
        peak_delay = max((w.get("max_queue_delay_ms", 0) for w in wire),
                         default=0)
        print("  wire: lost %d, queue dropped %d, max queue delay %d ms"
              % (lost, dropped, peak_delay))
    print()


def main(argv):
    if len(argv) < 2:
        print(__doc__)
        return 2
    out_dir = argv[1]
    names = argv[2:]
    if not names:
        names = sorted(f[:-5] for f in os.listdir(out_dir)
                       if f.endswith(".json"))
    for name in names:
        path = os.path.join(out_dir, name + ".json")
        if not os.path.exists(path):
            print("missing %s" % path)
            continue
        TraceScenario(path)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
