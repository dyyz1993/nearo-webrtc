#!/usr/bin/env python3
# Merges the two endpoint reports of the nearo demo into one summary:
# displayed fps, measured RTTs, wire loss, and each path's share of the
# received bytes. Server log lines (lease grants, releases) are counted
# from the log directory for the control plane side of the story - when
# --server_stats points at a /v1/stats snapshot, those counters lead and
# the log lines only cross-check them.
#
# With --steady_from_s / --fps_floor the report also judges the run the
# way the acceptance does: steady window display fps at or above the
# floor, the policy holding the rungs instead of walking them, no
# estimate collapse, the link condition inside the band, and a live
# control plane. --aggregate applies it to every run* directory below a
# directory and gives the overall verdict.
import argparse
import glob
import json
import os
import re
import sys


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


def steady_display_fps(receiver, steady_from_ms):
    """Displayed fps over the steady window, from cumulative counters.

    The per second `fps_per_second` closes its window only when a frame
    arrives, so a quiet stretch biases it; the frames_timeline deltas do
    not.
    """
    timeline = receiver.get("frames_timeline") or []
    in_window = [s for s in timeline if s.get("t_ms", 0) >= steady_from_ms]
    if len(in_window) < 2:
        return None
    first, last = in_window[0], in_window[-1]
    seconds = (last["t_ms"] - first["t_ms"]) / 1000.0
    if seconds <= 0:
        return None
    return (last["frames_displayed"] - first["frames_displayed"]) / seconds


def window_display_fps(receiver, steady_from_ms):
    """Per second displayed fps inside the steady window (for the min)."""
    timeline = receiver.get("frames_timeline") or []
    in_window = [s for s in timeline if s.get("t_ms", 0) >= steady_from_ms]
    out = []
    for prev, cur in zip(in_window, in_window[1:]):
        dt = (cur["t_ms"] - prev["t_ms"]) / 1000.0
        if dt > 0:
            out.append((cur["frames_displayed"] - prev["frames_displayed"])
                       / dt)
    return out


def judge_run(run_dir, steady_from_s=10.0, fps_floor=50, want_paths=None,
              server_stats=None, log_dir=None):
    """Returns (metrics, failures). `metrics` is a flat dict; `failures`
    lists the reasons the run did not pass."""
    receiver = load(os.path.join(run_dir, "receiver.json"))
    sender = load(os.path.join(run_dir, "sender.json"))
    if receiver is None or sender is None:
        return None, ["missing receiver.json or sender.json"]

    steady_from_ms = steady_from_s * 1000.0
    m = {}
    failures = []

    m["steady_display_fps"] = steady_display_fps(receiver, steady_from_ms)
    if m["steady_display_fps"] is None:
        failures.append(f"no frames_timeline past {steady_from_s}s")
    else:
        if m["steady_display_fps"] < fps_floor:
            failures.append(
                f"steady display fps {m['steady_display_fps']:.1f} < "
                f"{fps_floor}")
        per_second = window_display_fps(receiver, steady_from_ms)
        live = [f for f in per_second if f > 0.5]
        m["steady_display_fps_min"] = min(live) if live else 0.0

    timeline = [s for s in (sender.get("timeline") or [])
                if s.get("t_ms", 0) >= steady_from_ms]
    if timeline:
        at_floor = sum(1 for s in timeline
                       if s.get("policy_fps", 0) >= fps_floor)
        m["policy_fps_share"] = 100.0 * at_floor / len(timeline)
        if m["policy_fps_share"] < 95.0:
            failures.append(
                f"policy fps >= {fps_floor} only "
                f"{m['policy_fps_share']:.1f}% of the steady window")
    else:
        failures.append("no sender timeline past the steady start")

    rungs = [c for c in (sender.get("fps_changes") or [])
             if c.get("t_ms", 0) >= steady_from_ms]
    m["steady_fps_changes"] = len(rungs)
    if len(rungs) > 8:
        failures.append(f"{len(rungs)} fps changes in the steady window")
    first10 = [c for c in rungs
               if c.get("t_ms", 0) < steady_from_ms + 10000]
    downs = [c for c in first10 if c["to"] < c["from"]]
    ups = [c for c in first10 if c["to"] > c["from"]]
    if downs and ups:
        failures.append("fps gave a rung back inside the first 10 s")

    res_changes = [c for c in (sender.get("resolution_changes") or [])
                   if c.get("t_ms", 0) >= steady_from_ms]
    m["steady_resolution_changes"] = len(res_changes)
    if len(res_changes) > 3:
        failures.append(
            f"{len(res_changes)} resolution changes in the steady window")
    first10r = [c for c in res_changes
                if c.get("t_ms", 0) < steady_from_ms + 10000]
    if len({c["to"] for c in first10r}) > 1:
        failures.append("resolution ping-pong inside the first 10 s")

    # Display / encoded ratio over the steady window: how much of what the
    # encoder produced was actually shown. The encoded side reads the
    # sender's timeline, the displayed side the receiver's.
    enc_first = enc_last = None
    for s in (sender.get("timeline") or []):
        if s.get("t_ms", 0) < steady_from_ms:
            continue
        if enc_first is None:
            enc_first = s
        enc_last = s
    recv_tl = [s for s in (receiver.get("frames_timeline") or [])
               if s.get("t_ms", 0) >= steady_from_ms]
    if (enc_first and enc_last and len(recv_tl) >= 2
            and enc_last.get("t_ms", 0) - enc_first.get("t_ms", 0) > 0):
        encoded = (enc_last.get("frames_encoded", 0)
                   - enc_first.get("frames_encoded", 0))
        shown = (recv_tl[-1].get("frames_displayed", 0)
                 - recv_tl[0].get("frames_displayed", 0))
        if encoded > 0:
            m["display_ratio_pct"] = 100.0 * shown / encoded
            if m["display_ratio_pct"] < 95.0:
                failures.append(
                    f"display/encoded {m['display_ratio_pct']:.1f}% < 95%")

    usable = [s.get("policy_usable_kbps", 0) for s in timeline]
    if len(usable) >= 4:
        ordered = sorted(usable)
        median = ordered[len(ordered) // 2]
        worst_ratio = 1.0
        for i in range(0, len(timeline) - 1):
            window = []
            for s in timeline[i:]:
                if s["t_ms"] - timeline[i]["t_ms"] <= 2000:
                    window.append(s.get("policy_usable_kbps", 0))
                else:
                    break
            if window and median > 0:
                worst_ratio = min(worst_ratio, min(window) / median)
        m["usable_collapse_ratio"] = worst_ratio
        if median <= 0:
            failures.append("usable bandwidth collapsed to 0")
        elif worst_ratio < 0.5:
            failures.append(
                f"usable fell to {worst_ratio:.2f} of its median "
                f"(collapse)")

    # The link condition: RTT and loss inside the acceptance band, and the
    # path count the session wanted actually in use.
    rtts = sorted(p["rtt_ms"] for p in receiver.get("paths", [])
                  if p.get("rtt_ms", 0) > 40)
    if rtts:
        median_rtt = rtts[len(rtts) // 2]
        m["rtt_median_ms"] = median_rtt
        if not 200 <= median_rtt <= 300:
            failures.append(f"median RTT {median_rtt} ms outside 200-300")
    losses = [p["loss_ratio"] for p in receiver.get("paths", [])
              if p.get("expected_packets", 0) > 100]
    if losses:
        mean_loss = sum(losses) / len(losses)
        m["wire_loss_mean"] = mean_loss
        if not 0.15 <= mean_loss <= 0.25:
            failures.append(
                f"wire loss {mean_loss * 100:.1f}% outside 15-25%")
    if want_paths:
        counts = sorted(s.get("active_paths", 0) for s in timeline)
        median_active = counts[len(counts) // 2] if counts else 0
        m["active_paths"] = median_active
        if median_active != want_paths:
            failures.append(
                f"median active paths {median_active} != want "
                f"{want_paths}")

    # Control plane: the counters lead, the log cross-checks.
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
        failures.append("no lease request answered")
    if not usage:
        failures.append("no usage report accepted")
    if not releases:
        failures.append("lease never released")

    return m, failures


def print_summary(run_dir, receiver, sender, metrics):
    fps = receiver.get("fps_per_second", [])[10:]
    steady = [f for f in fps if f > 0.5]
    total = sum(p.get("rx_bytes", 0) for p in receiver.get("paths", []))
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


def judge_dir(run_dir, args, out):
    receiver = load(os.path.join(run_dir, "receiver.json"))
    sender = load(os.path.join(run_dir, "sender.json"))
    if receiver and sender:
        print_summary(run_dir, receiver, sender, None)
    metrics, failures = judge_run(
        run_dir,
        steady_from_s=args.steady_from_s,
        fps_floor=args.fps_floor,
        want_paths=args.want,
        server_stats=os.path.join(run_dir, "server-stats.json")
        if os.path.exists(os.path.join(run_dir, "server-stats.json"))
        else None,
        log_dir=os.path.join(run_dir, "log"))
    if metrics is None:
        print(f"VERDICT: FAIL ({'; '.join(failures)})")
        return False, {}
    print(f"VERDICT: {'PASS' if not failures else 'FAIL'}"
          f"{'' if not failures else ' (' + '; '.join(failures) + ')'}")
    if args.json_out:
        out[os.path.basename(run_dir.rstrip('/'))] = metrics | {
            "pass": not failures,
            "failures": failures,
        }
    return not failures, metrics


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
        for run_dir in run_dirs:
            ok, _ = judge_dir(run_dir, args, results)
            all_pass = all_pass and ok
        verdict = "PASS" if all_pass else "FAIL"
        print(f"\nAGGREGATE: {verdict} over {len(run_dirs)} runs")
        results["aggregate"] = {"pass": all_pass, "runs": len(run_dirs)}
    else:
        run_dir = args.run_dir
        if run_dir is None and args.receiver:
            run_dir = os.path.dirname(os.path.abspath(args.receiver))
        if run_dir is None:
            ap.error("need --run_dir or --receiver/--sender")
            return 2
        all_pass, _ = judge_dir(run_dir, args, results)

    if args.json_out:
        with open(args.json_out, "w") as f:
            json.dump(results, f, indent=1)
    return 0 if all_pass else 1


if __name__ == "__main__":
    sys.exit(main())
