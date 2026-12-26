#!/usr/bin/env python3
# Merges the two endpoint reports of the nearo demo into one summary:
# displayed fps, measured RTTs, wire loss, and each path's share of the
# received bytes. Server log lines (lease grants, releases) are counted
# from the log directory for the control plane side of the story - when
# --server_stats points at a /v1/stats snapshot, those counters lead and
# the log lines only cross-check them.
#
# With --steady_from_s / --fps_floor the report also judges the run the
# way the acceptance does. The steady window is the wall clock stretch
# both endpoints were alive for, starting `steady_from_s` past the
# sender's first sample: the receiver leaves about a second before the
# sender, and the sender's last second (feedback gone, paths evicted,
# usable at 0) is teardown noise. Older reports without wall clocks fall
# back to the t_ms window. The verdict line reads the steady display fps;
# everything else (rung counts, ratios, estimate collapse) is reported
# as secondary metrics. A run whose encoder queue starved (the machine,
# not the product) is VERDICT: INVALID and counts as neither.
# --aggregate applies all of it to every run* directory below a
# directory and gives the overall verdict.
import argparse
import glob
import json
import os
import re
import sys
from collections import Counter


def load(path):
    try:
        with open(path) as f:
            return json.load(f)
    except (OSError, ValueError):
        return None


def control_plane_counts(log_dir):
    grants = releases = renewals = usage = 0
    if log_dir:
        for f in glob.glob(log_dir + "/lease_server*"):
            text = open(f, errors="ignore").read()
            grants += len(re.findall(r"POST /v1/leases -> 200", text))
            renewals += len(re.findall(r"/renew -> 200", text))
            usage += len(re.findall(r"POST /v1/usage -> 200", text))
            releases += len(re.findall(r"DELETE /v1/leases/.* -> 204", text))
    return grants, renewals, usage, releases


def has_wall(timeline):
    return bool(timeline) and "wall_ms" in timeline[0]


def steady_window(sender, receiver, steady_from_ms):
    """The sender's timeline samples inside the steady window, with the
    t_ms bounds the change records are counted between.

    Wall clock mode: the window runs from the sender's first sample plus
    `steady_from_ms` to whichever endpoint stopped sampling first. Legacy
    mode (no wall clocks): everything from t_ms `steady_from_ms` on.
    """
    stl = sender.get("timeline") or []
    rtl = receiver.get("frames_timeline") or []
    wall = has_wall(stl) and has_wall(rtl)
    if not wall:
        t0 = steady_from_ms
        samples = [s for s in stl if s.get("t_ms", 0) >= t0]
        return samples, t0, float("inf"), False
    start = stl[0]["wall_ms"] + steady_from_ms
    end = min(stl[-1]["wall_ms"], rtl[-1]["wall_ms"])
    samples = [s for s in stl if start <= s["wall_ms"] <= end]
    if samples:
        t0 = samples[0]["t_ms"]
        t1 = samples[-1]["t_ms"]
    else:
        t0 = t1 = None
    return samples, t0, t1, True


def display_bounds(receiver, start_wall, end_wall, legacy_from_ms=0.0):
    """The receiver samples nearest at or before the two wall clock ends
    of the window. `None` bounds fall back to the samples past
    `legacy_from_ms` (legacy reports without wall clocks)."""
    timeline = receiver.get("frames_timeline") or []
    if start_wall is None:
        in_window = [s for s in timeline
                     if s.get("t_ms", 0) >= legacy_from_ms]
        return (in_window[0], in_window[-1]) if len(in_window) >= 2 else (None, None)
    first = last = None
    for s in timeline:
        wall = s.get("wall_ms")
        if wall is None:
            continue
        if wall <= start_wall:
            first = s
        if wall <= end_wall:
            last = s
    return first, last


def steady_display_fps(receiver, steady_from_ms, sender=None):
    """Displayed fps over the steady window, from cumulative counters.

    The per second `fps_per_second` closes its window only when a frame
    arrives, so a quiet stretch biases it; the frames_timeline deltas do
    not. The window is the wall clock stretch both endpoints were alive
    for when the reports carry wall clocks.
    """
    timeline = receiver.get("frames_timeline") or []
    start_wall = end_wall = None
    if sender is not None and has_wall(timeline) and has_wall(sender.get("timeline") or []):
        stl = sender["timeline"]
        start_wall = stl[0]["wall_ms"] + steady_from_ms
        end_wall = min(stl[-1]["wall_ms"], timeline[-1]["wall_ms"])
    first, last = display_bounds(receiver, start_wall, end_wall,
                                 steady_from_ms)
    if first is None or last is None or first is last:
        return None
    seconds = ((last.get("wall_ms", last.get("t_ms", 0)) -
                first.get("wall_ms", first.get("t_ms", 0))) / 1000.0)
    if seconds <= 0:
        return None
    return (last["frames_displayed"] - first["frames_displayed"]) / seconds


def window_display_fps(receiver, start_wall, end_wall, steady_from_ms):
    """Per second displayed fps inside the steady window (for the min)."""
    timeline = receiver.get("frames_timeline") or []
    if start_wall is None:
        in_window = [s for s in timeline if s.get("t_ms", 0) >= steady_from_ms]
    else:
        in_window = [s for s in timeline
                     if s.get("wall_ms", 0) and start_wall <= s["wall_ms"] <= end_wall]
    out = []
    for prev, cur in zip(in_window, in_window[1:]):
        key = "wall_ms" if start_wall is not None and "wall_ms" in cur else "t_ms"
        dt = (cur[key] - prev[key]) / 1000.0
        if dt > 0:
            out.append((cur["frames_displayed"] - prev["frames_displayed"])
                       / dt)
    return out


def resolution_phases(sender, receiver):
    """Per resolution phase: duration, encode fps, display fps, usable
    median. The phases come from the sender's timeline; the display side
    is the receiver's frames_timeline intervals, attributed to the phase
    that covered them."""
    stl = sender.get("timeline") or []
    if not stl:
        return []
    key = "wall_ms" if has_wall(stl) else "t_ms"
    phases = []
    cur = None
    for s in stl:
        at = s.get(key)
        if at is None:
            continue
        res = s.get("resolution")
        if cur is None or res != cur["resolution"]:
            if cur is not None:
                phases.append(cur)
            cur = {"resolution": res, "start": at, "end": at,
                   "usable": [], "enc_fps": []}
        cur["end"] = at
        if "policy_usable_kbps" in s:
            cur["usable"].append(s["policy_usable_kbps"])
        if "encode_fps" in s:
            cur["enc_fps"].append(s["encode_fps"])
    if cur is not None:
        phases.append(cur)

    rtl = receiver.get("frames_timeline") or []
    rkey = "wall_ms" if has_wall(rtl) else "t_ms"
    for phase in phases:
        phase["display_frames"] = 0
        phase["display_s"] = 0.0
    for prev, cur_s in zip(rtl, rtl[1:]):
        if rkey not in prev or rkey not in cur_s:
            continue
        mid = (prev[rkey] + cur_s[rkey]) / 2.0
        dt = (cur_s[rkey] - prev[rkey]) / 1000.0
        if dt <= 0:
            continue
        frames = cur_s["frames_displayed"] - prev["frames_displayed"]
        for phase in phases:
            if phase["start"] <= mid <= phase["end"]:
                phase["display_frames"] += frames
                phase["display_s"] += dt
                break
    for phase in phases:
        phase["duration_s"] = (phase["end"] - phase["start"]) / 1000.0
        usable = phase["usable"]
        phase["usable_median_kbps"] = (
            sorted(usable)[len(usable) // 2] if usable else None)
        phase["enc_fps_mean"] = (
            sum(phase["enc_fps"]) / len(phase["enc_fps"])
            if phase["enc_fps"] else None)
        phase["display_fps"] = (phase["display_frames"] / phase["display_s"]
                                if phase["display_s"] > 0 else None)
    return phases


def print_phase_table(phases):
    if not phases:
        return
    print("\nper resolution phase:")
    print("  resolution  from_s   to_s  dur_s  enc_fps  disp_fps  "
          "usable_median_kbps")
    for p in phases:
        enc = (f"{p['enc_fps_mean']:.1f}"
               if p["enc_fps_mean"] is not None else "-")
        disp = (f"{p['display_fps']:.1f}"
                if p["display_fps"] is not None else "-")
        usable = (f"{p['usable_median_kbps']:.0f}"
                  if p["usable_median_kbps"] is not None else "-")
        print(f"  {str(p['resolution']):>10}  {p['start']/1000.0:6.1f}"
              f"  {p['end']/1000.0:6.1f}  {p['duration_s']:5.1f}"
              f"  {enc:>7}  {disp:>8}  {usable:>18}")


def encoder_starved(sender):
    """The INVALID verdict: the encoder queue shed more than 3% of the
    input frames, so the run measured the machine. `None` when the
    report predates the counters or the share is inside the band."""
    inp = sender.get("input_frames")
    dropped = sender.get("frames_dropped_by_encoder_queue")
    if not inp or dropped is None:
        return None
    share = dropped / float(inp)
    if share > 0.03:
        return (f"encoder starved: {dropped}/{inp} input frames dropped "
                f"on the encoder queue ({100.0 * share:.1f}% > 3%)")
    return None


def judge_run(run_dir, steady_from_s=10.0, fps_floor=50, want_paths=None,
              server_stats=None, log_dir=None):
    """Returns (metrics, primary_failures, secondary, invalid).

    `primary_failures` is the verdict line: the steady display fps (and a
    missing timeline). `secondary` lists everything the report carries but
    the verdict does not read (rung counts, ratios, estimate collapse).
    `invalid` is set when the run did not measure the product: the
    encoder queue starved (the machine was busy), the link left the
    acceptance band, or the control plane never leased.
    """
    receiver = load(os.path.join(run_dir, "receiver.json"))
    sender = load(os.path.join(run_dir, "sender.json"))
    if receiver is None or sender is None:
        return None, ["missing receiver.json or sender.json"], [], \
            "missing receiver.json or sender.json"

    steady_from_ms = steady_from_s * 1000.0
    m = {}
    primary = []
    secondary = []
    invalid = encoder_starved(sender)
    m["invalid_reason"] = invalid

    samples, t0, t1, wall = steady_window(sender, receiver, steady_from_ms)
    start_wall = end_wall = None
    rtl = receiver.get("frames_timeline") or []
    if wall and has_wall(rtl) and samples:
        start_wall = samples[0]["wall_ms"]
        end_wall = min(samples[-1]["wall_ms"], rtl[-1]["wall_ms"])

    m["steady_display_fps"] = steady_display_fps(receiver, steady_from_ms,
                                                 sender if wall else None)
    if m["steady_display_fps"] is None:
        primary.append(f"no frames_timeline past {steady_from_s}s")
    else:
        if m["steady_display_fps"] < fps_floor:
            primary.append(
                f"steady display fps {m['steady_display_fps']:.1f} < "
                f"{fps_floor}")
        per_second = window_display_fps(receiver, start_wall, end_wall,
                                        steady_from_ms)
        live = [f for f in per_second if f > 0.5]
        m["steady_display_fps_min"] = min(live) if live else 0.0

    if samples:
        at_floor = sum(1 for s in samples
                       if s.get("policy_fps", 0) >= fps_floor)
        m["policy_fps_share"] = 100.0 * at_floor / len(samples)
        if m["policy_fps_share"] < 95.0:
            secondary.append(
                f"policy fps >= {fps_floor} only "
                f"{m['policy_fps_share']:.1f}% of the steady window")
    else:
        primary.append("no sender timeline past the steady start")

    changes = [c for c in (sender.get("fps_changes") or [])
               if t0 is not None and t0 <= c.get("t_ms", 0) <= t1]
    m["steady_fps_changes"] = len(changes)
    if len(changes) > 8:
        secondary.append(f"{len(changes)} fps changes in the steady window")
    first10 = [c for c in changes if c.get("t_ms", 0) < t0 + 10000]
    downs = [c for c in first10 if c["to"] < c["from"]]
    ups = [c for c in first10 if c["to"] > c["from"]]
    if downs and ups:
        secondary.append("fps gave a rung back inside the first 10 s")
    m["fps_change_reasons"] = dict(sorted(
        Counter(c.get("reason", "?") for c in changes).items()))

    res_changes = [c for c in (sender.get("resolution_changes") or [])
                   if t0 is not None and t0 <= c.get("t_ms", 0) <= t1]
    m["steady_resolution_changes"] = len(res_changes)
    if len(res_changes) > 3:
        secondary.append(
            f"{len(res_changes)} resolution changes in the steady window")
    first10r = [c for c in res_changes if c.get("t_ms", 0) < t0 + 10000]
    if len({c["to"] for c in first10r}) > 1:
        secondary.append("resolution ping-pong inside the first 10 s")
    m["resolution_change_reasons"] = dict(sorted(
        Counter(c.get("reason", "?") for c in res_changes).items()))

    # Display / encoded ratio over the steady window: how much of what the
    # encoder produced was actually shown. The encoded side reads the
    # in-window sender samples, the displayed side the receiver's.
    first_disp, last_disp = display_bounds(receiver, start_wall, end_wall,
                                           steady_from_ms)
    if (samples and first_disp is not None and last_disp is not None
            and samples[-1].get("t_ms", 0) - samples[0].get("t_ms", 0) > 0):
        encoded = (samples[-1].get("frames_encoded", 0)
                   - samples[0].get("frames_encoded", 0))
        shown = (last_disp.get("frames_displayed", 0)
                 - first_disp.get("frames_displayed", 0))
        if encoded > 0:
            m["display_ratio_pct"] = 100.0 * shown / encoded
            if m["display_ratio_pct"] < 95.0:
                secondary.append(
                    f"display/encoded {m['display_ratio_pct']:.1f}% < 95%")

    usable = [s.get("policy_usable_kbps", 0) for s in samples]
    if len(usable) >= 4:
        ordered = sorted(usable)
        median = ordered[len(ordered) // 2]
        worst_ratio = 1.0
        for i in range(0, len(samples) - 1):
            window = []
            for s in samples[i:]:
                if s["t_ms"] - samples[i]["t_ms"] <= 2000:
                    window.append(s.get("policy_usable_kbps", 0))
                else:
                    break
            if window and median > 0:
                worst_ratio = min(worst_ratio, min(window) / median)
        m["usable_collapse_ratio"] = worst_ratio
        if median <= 0:
            secondary.append("usable bandwidth collapsed to 0")
        elif worst_ratio < 0.5:
            secondary.append(
                f"usable fell to {worst_ratio:.2f} of its median "
                f"(collapse)")
    m["usable_zero_samples"] = sum(1 for u in usable if u <= 0)

    # The link condition: RTT and loss inside the acceptance band, and the
    # path count the session wanted actually in use. Outside the band the
    # run did not measure the acceptance condition.
    rtts = sorted(p["rtt_ms"] for p in receiver.get("paths", [])
                  if p.get("rtt_ms", 0) > 40)
    if rtts:
        median_rtt = rtts[len(rtts) // 2]
        m["rtt_median_ms"] = median_rtt
        if not 200 <= median_rtt <= 300:
            invalid = invalid or \
                f"median RTT {median_rtt} ms outside 200-300"
    losses = [p["loss_ratio"] for p in receiver.get("paths", [])
              if p.get("expected_packets", 0) > 100]
    if losses:
        mean_loss = sum(losses) / len(losses)
        m["wire_loss_mean"] = mean_loss
        if not 0.15 <= mean_loss <= 0.25:
            invalid = invalid or \
                f"wire loss {mean_loss * 100:.1f}% outside 15-25%"
    if want_paths:
        counts = sorted(s.get("active_paths", 0) for s in samples)
        median_active = counts[len(counts) // 2] if counts else 0
        m["active_paths"] = median_active
        if median_active != want_paths:
            secondary.append(
                f"median active paths {median_active} != want "
                f"{want_paths}")

    # Control plane: the counters lead, the log cross-checks. Without a
    # lease the session is not the product's shape at all.
    grants = renewals = usage = releases = None
    stats = load(server_stats) if server_stats else None
    if stats:
        grants = stats.get("lease_requests_ok", 0)
        renewals = stats.get("renewals_ok", 0)
        usage = stats.get("usage_reports_ok", 0)
        releases = stats.get("leases_released", 0)
        m["leases_granted"] = stats.get("leases_granted", 0)
    else:
        grants, renewals, usage, releases = control_plane_counts(log_dir)
    m["control_grants"] = grants or 0
    m["control_usage_reports"] = usage or 0
    m["control_releases"] = releases or 0
    if not grants:
        invalid = invalid or "no lease request answered"
    if not usage:
        invalid = invalid or "no usage report accepted"
    if not releases:
        invalid = invalid or "lease never released"

    return m, primary, secondary, invalid


def print_summary(run_dir, receiver, sender, metrics):
    fps = receiver.get("fps_per_second", [])[10:]
    steady = [f for f in fps if f > 0.5]
    paths = sorted(receiver.get("paths", []),
                   key=lambda p: -p.get("contribution_pct", 0))
    rtts = sorted({p["rtt_ms"] for p in receiver.get("paths", [])
                   if p["rtt_ms"] > 40})
    losses = [p["loss_ratio"] for p in receiver.get("paths", [])
              if p.get("expected_packets", 0) > 100]
    print(f"\n=== nearo demo summary ({run_dir}) ===")
    print(f"session            : {receiver.get('session_id')}")
    print(f"sender lease       : {sender.get('has_lease')}"
          f"  receiver lease: {receiver.get('has_lease')}")
    print(f"sender policy      : {sender.get('resolution')} @ "
          f"{sender.get('policy_fps')} fps"
          f" (frames encoded {sender.get('frames_encoded')})")
    print(f"receiver display   : {receiver.get('frames_displayed')} frames,"
          f" decoded {receiver.get('frames_decoded')},"
          f" dropped {receiver.get('frames_dropped')},"
          f" freezes {receiver.get('freeze_count')}")
    if steady:
        print(f"display fps [10 s+]: mean {sum(steady)/len(steady):.1f},"
              f" min {min(steady):.1f}, max {max(steady):.1f}"
              f" over {len(steady)} s")
    if metrics:
        print(f"steady window      : display "
              f"{metrics.get('steady_display_fps', 0):.1f} fps"
              f" (min {metrics.get('steady_display_fps_min', 0):.1f}),"
              f" policy@floor {metrics.get('policy_fps_share', 0):.1f}%,"
              f" fps changes {metrics.get('steady_fps_changes', 0)},"
              f" res changes {metrics.get('steady_resolution_changes', 0)}")
        inp = sender.get("input_frames")
        dropped = sender.get("frames_dropped_by_encoder_queue")
        if inp:
            print(f"encoder queue      : {dropped} of {inp} input frames"
                  f" dropped ({100.0 * dropped / float(inp):.1f}%)")
    print(f"measured RTT       : {rtts[0]}-{rtts[-1]} ms" if rtts
          else "no rtt")
    if losses:
        print(f"wire loss          : {min(losses):.2f}-{max(losses):.2f}"
              f" (mean {sum(losses)/len(losses):.2f})")
    print(f"paths used         : "
          f"{sum(1 for p in paths if p.get('bytes', 0) > 0)}"
          f" of {len(paths)} leased")
    print("per path contribution of received bytes:")
    for p in paths:
        print(f"  {p['path_id']}: {p.get('contribution_pct', 0):5.1f}%"
              f"  ({p.get('rx_bytes', 0)/1e6:.1f} MB rx,"
              f" rtt {p.get('rtt_ms')} ms,"
              f" loss {p.get('loss_ratio', 0)*100:.1f}%)")
    if metrics:
        print(f"control plane      : {metrics.get('control_grants', 0)}"
              f" lease requests answered,"
              f" {metrics.get('control_usage_reports', 0)} usage reports,"
              f" {metrics.get('control_releases', 0)} releases")
    counters = sender.get("estimate_counters")
    if counters:
        shown = {k: v for k, v in counters.items() if v}
        if shown:
            print("estimate counters : " + ", ".join(
                f"{k}={v}" for k, v in sorted(shown.items())))
    print_phase_table(resolution_phases(sender, receiver))


def judge_dir(run_dir, args, out):
    receiver = load(os.path.join(run_dir, "receiver.json"))
    sender = load(os.path.join(run_dir, "sender.json"))
    if receiver and sender:
        print_summary(run_dir, receiver, sender, None)
    metrics, primary, secondary, invalid = judge_run(
        run_dir,
        steady_from_s=args.steady_from_s,
        fps_floor=args.fps_floor,
        want_paths=args.want,
        server_stats=os.path.join(run_dir, "server-stats.json")
        if os.path.exists(os.path.join(run_dir, "server-stats.json"))
        else None,
        log_dir=os.path.join(run_dir, "log"))
    if metrics is None:
        print(f"VERDICT: FAIL ({'; '.join(primary)})")
        return False, {}, False
    for note in secondary:
        print(f"note: {note}")
    if invalid:
        print(f"VERDICT: INVALID ({invalid})")
    else:
        print(f"VERDICT: {'PASS' if not primary else 'FAIL'}"
              f"{'' if not primary else ' (' + '; '.join(primary) + ')'}")
    if args.json_out:
        entry = metrics | {
            "pass": not primary and not invalid,
            "failures": primary,
            "secondary": secondary,
            "invalid": invalid,
        }
        out[os.path.basename(run_dir.rstrip('/'))] = entry
    return not primary and not invalid, metrics, not invalid


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--receiver")
    ap.add_argument("--sender")
    ap.add_argument("--server", help="lease server log directory")
    ap.add_argument("--server_stats", help="/v1/stats snapshot json")
    ap.add_argument("--run_dir",
                    help="run directory to judge (receiver.json + "
                         "sender.json below it)")
    ap.add_argument("--steady_from_s", type=float, default=10.0)
    ap.add_argument("--fps_floor", type=int, default=50)
    ap.add_argument("--want", type=int)
    ap.add_argument("--json_out", help="write the metrics as json here")
    ap.add_argument("--aggregate", help="judge every run* dir below this")
    args = ap.parse_args()

    results = {}
    all_pass = True
    if args.aggregate:
        run_dirs = sorted(
            d for d in glob.glob(os.path.join(args.aggregate, "run*"))
            if os.path.isdir(d))
        if not run_dirs:
            print(f"no run* directories below {args.aggregate}")
            return 1
        valid = 0
        invalid = 0
        for run_dir in run_dirs:
            ok, _, counted = judge_dir(run_dir, args, results)
            if not counted:
                invalid += 1
            else:
                valid += 1
                all_pass = all_pass and ok
        if invalid:
            verdict = f"INVALID runs present: {invalid} of {len(run_dirs)}"
        else:
            verdict = "PASS" if all_pass else "FAIL"
        print(f"\nAGGREGATE: {verdict} over {len(run_dirs)} runs"
              f" ({valid} valid, {invalid} invalid)")
        results["aggregate"] = {"pass": all_pass and invalid == 0,
                                "runs": len(run_dirs),
                                "valid": valid,
                                "invalid": invalid}
    else:
        run_dir = args.run_dir
        if run_dir is None and args.receiver:
            run_dir = os.path.dirname(os.path.abspath(args.receiver))
        if run_dir is None:
            ap.error("need --run_dir or --receiver/--sender")
            return 2
        all_pass, _, _ = judge_dir(run_dir, args, results)

    if args.json_out:
        with open(args.json_out, "w") as f:
            json.dump(results, f, indent=1)
    return 0 if all_pass else 1


if __name__ == "__main__":
    sys.exit(main())
