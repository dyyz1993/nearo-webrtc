#!/usr/bin/env python3
# Merges the two endpoint reports of the nearo demo into one summary:
# displayed fps, measured RTTs, wire loss, and each path's share of the
# received bytes. Server log lines (lease grants, releases) are counted
# from the log directory for the control plane side of the story.
import argparse
import glob
import json
import re


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--receiver", required=True)
    ap.add_argument("--sender", required=True)
    ap.add_argument("--server", help="lease server log directory")
    args = ap.parse_args()

    r = json.load(open(args.receiver))
    s = json.load(open(args.sender))
    fps = r.get("fps_per_second", [])[10:]
    steady = [f for f in fps if f > 0.5]
    total = sum(p.get("rx_bytes", 0) for p in r.get("paths", []))
    paths = sorted(r.get("paths", []),
                   key=lambda p: -p.get("contribution_pct", 0))
    rtts = sorted({p["rtt_ms"] for p in r.get("paths", []) if p["rtt_ms"] > 40})
    losses = [p["loss_ratio"] for p in r.get("paths", [])
              if p.get("expected_packets", 0) > 100]

    grants = releases = 0
    if args.server:
        for f in glob.glob(args.server + "/lease_server*"):
            text = open(f, errors="ignore").read()
            grants += len(re.findall(r"POST /v1/leases -> 200", text))
            releases += len(re.findall(r"DELETE /v1/leases/.* -> 204", text))

    print("\n=== nearo demo summary ===")
    print(f"session            : {r.get('session_id')}")
    print(f"sender lease       : {s.get('has_lease')}  receiver lease: {r.get('has_lease')}")
    print(f"sender policy      : {s.get('resolution')} @ {s.get('policy_fps')} fps"
          f" (frames encoded {s.get('frames_encoded')})")
    print(f"receiver display   : {r.get('frames_displayed')} frames,"
          f" decoded {r.get('frames_decoded')}, dropped {r.get('frames_dropped')},"
          f" freezes {r.get('freeze_count')}")
    if steady:
        print(f"display fps [10 s+]: mean {sum(steady)/len(steady):.1f},"
              f" min {min(steady):.1f}, max {max(steady):.1f}"
              f" over {len(steady)} s")
    print(f"measured RTT       : {rtts[0]}-{rtts[-1]} ms" if rtts else "no rtt")
    if losses:
        print(f"wire loss          : {min(losses):.2f}-{max(losses):.2f}"
              f" (mean {sum(losses)/len(losses):.2f})")
    print(f"paths used         : {sum(1 for p in paths if p.get('bytes', 0) > 0)}"
          f" of {len(paths)} leased")
    print("per path contribution of received bytes:")
    for p in paths:
        print(f"  {p['path_id']}: {p.get('contribution_pct', 0):5.1f}%"
              f"  ({p.get('rx_bytes', 0)/1e6:.1f} MB rx,"
              f" rtt {p.get('rtt_ms')} ms,"
              f" loss {p.get('loss_ratio', 0)*100:.1f}%)")
    if args.server:
        print(f"control plane      : {grants} lease grants, {releases} releases")


if __name__ == "__main__":
    main()
