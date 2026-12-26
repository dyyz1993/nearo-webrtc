#!/usr/bin/env python3
# Unit tests for make_demo_report's judge. Run directly:
#   python3 nearo/deploy/make_demo_report_unittest.py
# Exits non-zero on the first failure, prints PASS per case.
import json
import os
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import make_demo_report as mdr  # noqa: E402


def write_run(run_dir, sender, receiver):
    os.makedirs(run_dir, exist_ok=True)
    with open(os.path.join(run_dir, "sender.json"), "w") as f:
        json.dump(sender, f)
    with open(os.path.join(run_dir, "receiver.json"), "w") as f:
        json.dump(receiver, f)
    stats = os.path.join(run_dir, "server-stats.json")
    with open(stats, "w") as f:
        json.dump({"lease_requests_ok": 2, "renewals_ok": 2,
                   "usage_reports_ok": 12, "leases_released": 1,
                   "leases_granted": 1}, f)
    return stats


def base_receiver(walls):
    """frames_timeline with one displayed frame per second at `walls`."""
    return {"session_id": "demo",
            "paths": [{"rtt_ms": 250, "loss_ratio": 0.2,
                       "expected_packets": 1000}],
            "frames_timeline": [
                {"t_ms": i * 1000, "wall_ms": w, "frames_displayed": i + 1,
                 "frames_decoded": i + 1, "frames_dropped": 0}
                for i, w in enumerate(walls)],
            }


def base_sender(walls, usable=100000):
    n = len(walls)
    return {"timeline": [
        {"t_ms": i * 100, "wall_ms": walls[0] + i * 100,
         "resolution": "1440p", "policy_fps": 60,
         "policy_usable_kbps": usable, "policy_budget_kbps": 20000,
         "policy_overhead_kbps": 5000, "frames_encoded": i,
         "active_paths": 10, "encode_fps": 60}
        for i in range(n)],
        "fps_changes": [], "resolution_changes": [],
        "paths": []}


def test_window_intersection_strips_teardown():
    # The sender samples to wall 60000, the receiver leaves at wall 59000.
    # The sender's last second - the teardown artifact, usable at 0 - must
    # not be in the steady window, or every run reads as a collapse.
    sender = base_sender(list(range(0, 60000, 100)))
    for s in sender["timeline"]:
        if s["wall_ms"] > 59000:
            s["policy_usable_kbps"] = 0
            s["policy_fps"] = 0
    receiver = base_receiver(list(range(0, 59001, 1000)))
    with tempfile.TemporaryDirectory() as tmp:
        run = os.path.join(tmp, "run1")
        stats = write_run(run, sender, receiver)
        metrics, primary, secondary, invalid = mdr.judge_run(
            run, steady_from_s=10.0, fps_floor=1, server_stats=stats)
    assert invalid is None, invalid
    assert not primary, primary
    assert metrics["usable_zero_samples"] == 0, metrics
    assert metrics["usable_collapse_ratio"] == 1.0, metrics
    assert metrics["steady_display_fps"] is not None
    # Display fps: 51 displayed frames over the [10 s, 59 s] window the
    # receiver was alive for.
    assert abs(metrics["steady_display_fps"] - 1.0) < 0.1, metrics
    print("PASS WindowIntersectionStripsTeardown")


def test_encoder_starvation_is_invalid():
    # More than 3% of the input frames dropped on the encoder queue: the
    # run measured the machine. INVALID, not FAIL - it counts as neither.
    sender = base_sender(list(range(0, 60000, 100)))
    sender["input_frames"] = 1000
    sender["frames_dropped_by_encoder_queue"] = 40
    receiver = base_receiver(list(range(0, 59001, 1000)))
    with tempfile.TemporaryDirectory() as tmp:
        run = os.path.join(tmp, "run1")
        stats = write_run(run, sender, receiver)
        metrics, primary, secondary, invalid = mdr.judge_run(
            run, steady_from_s=10.0, fps_floor=1, server_stats=stats)
    assert invalid is not None and "encoder starved" in invalid, invalid
    assert not primary, primary
    # A share inside the band is not invalid, and reports without the
    # counters are not either.
    sender["frames_dropped_by_encoder_queue"] = 20
    with tempfile.TemporaryDirectory() as tmp:
        run = os.path.join(tmp, "run1")
        stats = write_run(run, sender, receiver)
        _, _, _, invalid = mdr.judge_run(run, steady_from_s=10.0,
                                         fps_floor=50, server_stats=stats)
    assert invalid is None, invalid
    sender.pop("input_frames")
    sender.pop("frames_dropped_by_encoder_queue")
    with tempfile.TemporaryDirectory() as tmp:
        run = os.path.join(tmp, "run1")
        stats = write_run(run, sender, receiver)
        _, _, _, invalid = mdr.judge_run(run, steady_from_s=10.0,
                                         fps_floor=50, server_stats=stats)
    assert invalid is None, invalid
    print("PASS EncoderStarvationIsInvalid")


def test_resolution_phase_attribution():
    # Two phases: 1440p for the first half, 720p for the second. The
    # display intervals fall into the phase their midpoint sits in, and
    # each phase reads its own duration, encode fps and usable median.
    walls = list(range(0, 20000, 100))
    sender = base_sender(walls)
    for s in sender["timeline"]:
        if s["wall_ms"] >= 10000:
            s["resolution"] = "720p"
            s["policy_usable_kbps"] = 20000
        s["encode_fps"] = 60 if s["wall_ms"] < 10000 else 30
    # The receiver shows one frame a second until wall 15000, then stops.
    receiver = base_receiver(list(range(0, 15001, 1000)))
    with tempfile.TemporaryDirectory() as tmp:
        run = os.path.join(tmp, "run1")
        stats = write_run(run, sender, receiver)
        mdr.judge_run(run, steady_from_s=1.0, fps_floor=1,
                      server_stats=stats)
        sender_loaded = mdr.load(os.path.join(run, "sender.json"))
        receiver_loaded = mdr.load(os.path.join(run, "receiver.json"))
    phases = mdr.resolution_phases(sender_loaded, receiver_loaded)
    assert len(phases) == 2, phases
    first, second = phases
    assert first["resolution"] == "1440p" and second["resolution"] == "720p"
    assert abs(first["duration_s"] - 9.9) < 0.2, first
    assert abs(second["duration_s"] - 9.9) < 0.2, second
    assert first["display_s"] > 0 and second["display_s"] > 0, phases
    assert abs(first["display_fps"] - 1.0) < 0.2, first
    # The receiver stopped at 15 s: the second phase's display covers
    # [10 s, 15 s] only, and its last interval is short.
    assert second["display_s"] < second["duration_s"], second
    assert first["usable_median_kbps"] == 100000, first
    assert second["usable_median_kbps"] == 20000, second
    assert abs(first["enc_fps_mean"] - 60) < 1, first
    assert abs(second["enc_fps_mean"] - 30) < 1, second
    print("PASS ResolutionPhaseAttribution")


def main():
    test_window_intersection_strips_teardown()
    test_encoder_starvation_is_invalid()
    test_resolution_phase_attribution()
    print("ALL PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
