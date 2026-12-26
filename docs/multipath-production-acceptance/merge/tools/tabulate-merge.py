#!/usr/bin/env python3
"""Tabulate the before/after measurement of the productionization merge.

Reads the harness text logs under <dir>/before and <dir>/after and prints, per
scenario, the numbers that go into the comparison table, plus the 60 fps matrix.

usage: tabulate-merge.py <dir-with-before-and-after>
"""
import pathlib
import re
import sys

SCENARIOS = ["sweep", "loss20", "direct_blackhole", "shared_uplink", "manual_1080p", "vp8", "av1", "real_time"]
PHASE = re.compile(r"^\s+(720p|1080p|1440p|4k)\s+[\d.]+-\s*[\d.]+ s:.*?freezes (\d+), max gap (\d+) ms")


def num(pattern: str, text: str, default=""):
    m = re.search(pattern, text, re.M)
    return m.group(1) if m else default


def parse(path: pathlib.Path) -> dict:
    t = path.read_text(encoding="utf-8", errors="replace")
    d = {}
    d["checks"] = num(r"checks: (\d+ of \d+ passed)", t)
    d["failed"] = str(len(set(re.findall(r"^\s+FAIL (\S+):", t, re.M))))
    d["display"] = num(r"display_follows_encode: (\d+ of \d+ encoded frames displayed)", t)
    m = re.search(r"display_follows_encode: (\d+) of (\d+)", t)
    d["display_pct"] = f"{100 * int(m.group(1)) / int(m.group(2)):.1f}%" if m else ""
    d["first_frame"] = num(r"first_frame: first displayed frame at (\d+) ms", t)
    d["path_ready"] = num(r"first path ready\s+(\d+) ms", t)
    d["settled"] = num(r"quality: settled (.+)", t)
    d["evictions"] = num(r"evictions: (\d+)", t)
    decodes = re.findall(r"^decode: (\d+) decoded \((\d+) key\), (\d+) dropped by receiver, (\d+) freezes, jitter buffer (\d+) ms", t, re.M)
    if decodes:
        d["decoded"], d["keyframes"], d["rx_dropped"], d["freezes"], d["jitter"] = decodes[-1]
    else:
        d["decoded"] = d["keyframes"] = d["rx_dropped"] = d["freezes"] = d["jitter"] = ""
    gaps, hitches, freezes = [], [], []
    for line in t.splitlines():
        m = PHASE.match(line)
        if m:
            gaps.append(int(m.group(3)))
            freezes.append(int(m.group(2)))
    d["max_gap"] = str(max(gaps)) if gaps else ""
    d["freezes_phases"] = str(sum(freezes)) if freezes else ""
    sw = {}
    for name, at, how in re.findall(r"switch (sweep-(?:up-1440p|up-4k|down-1080p))\s+expect \w+\s*: shown at (\d+) ms \((\d+ ms|never)", t):
        sw[name] = how
    d["switch"] = sw
    return d


def main() -> int:
    root = pathlib.Path(sys.argv[1])
    rows = {}
    for side in ("before", "after"):
        for sc in SCENARIOS:
            rows[(side, sc)] = parse(root / side / f"e2e-{sc}.log")
    cols = [("checks", "过/总"), ("display_pct", "显示/编码"), ("freezes", "冻结"), ("max_gap", "最长间隔ms"),
            ("first_frame", "首帧ms"), ("path_ready", "路径就绪ms"), ("settled", "最终档位"), ("evictions", "逐出")]
    print("| 场景 | 项 | 合并前 | 合并后 |")
    print("|---|---|---|---|")
    for sc in SCENARIOS:
        b, a = rows[("before", sc)], rows[("after", sc)]
        first = True
        for key, label in cols:
            name = sc if first else ""
            first = False
            print(f"| {name} | {label} | {b[key]} | {a[key]} |")
    print()
    print("| 切换 | 合并前 | 合并后 |")
    print("|---|---|---|")
    for sc in ("sweep", "vp8", "av1"):
        b, a = rows[("before", sc)]["switch"], rows[("after", sc)]["switch"]
        for k in ("sweep-up-1440p", "sweep-up-4k", "sweep-down-1080p"):
            print(f"| {sc} {k.replace('sweep-', '')} | {b.get(k, '')} | {a.get(k, '')} |")
    print()
    for side in ("before", "after"):
        print(f"--- {side} 60 fps 矩阵")
        print((root / side / "sim-summary.txt").read_text(encoding="utf-8").strip())
    return 0


if __name__ == "__main__":
    sys.exit(main())
