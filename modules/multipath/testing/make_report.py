#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Build the self-contained Nearo multipath deliverable report (report.html).

Reads the JSON harness reports written by multipath_e2e_harness from a
directory of run outputs -- one sub-directory per comparison group, one
directory per run -- and writes a single self-contained HTML file:

  * a summary table of the acceptance checks per scenario,
  * a comparison table of the run groups (D / C / A),
  * per-scenario inline-SVG charts:
      (a) send rate vs aggregate capacity over time,
      (b) display fps over time,
      (c) resolution over time (step chart),
      (d) path loss and parity overhead,
  * the MP4 clips rendered from the group-D frame dumps, embedded with
    relative <video> tags,
  * an explicit note that group B (LiveKit) is out of scope.

Everything is inlined: plain SVG polylines/paths generated from the JSON,
CSS in a <style> block, and one <script> block carrying only the hover /
tooltip layer.  No external files, no libraries, no CDN links.  The SVG is
inlined into the HTML document, so it lives in the HTML namespace and needs
no xmlns attributes; the file contains no absolute URLs at all.

Standard library only.  Python >= 3.8.

Usage:
  python3 make_report.py --raw-dir out/deliverables/raw \
                         --out out/deliverables/report.html \
                         [--video-rel video]

Layout expected under --raw-dir (produced by run_deliverables.sh):

  raw/<group>/<scenario>/<scenario>.json      harness JSON report
  raw/<group>/<scenario>/<scenario>.txt       harness text summary (optional)
  raw/<group>/<scenario>/<scenario>.y4m       frame dump (optional, group D)
  raw/run_config.json                         optional: how the runs were made

Exit codes: 0 everything expected is present and the required groups pass
all their checks; 2 a JSON report is missing for a group/scenario pair that
another group ran (or nothing was found); 3 a required group finished but
failed at least one acceptance check.  The report is written in every case,
so failures are always visible in it.
"""

from __future__ import annotations

import argparse
import html
import json
import math
import os
import sys
from datetime import datetime, timezone

# --------------------------------------------------------------------------
# Fixed comparison structure.  Groups are compared in this order and the
# categorical palette slots are assigned to the groups in this order, so a
# group keeps its colour on every chart on the page (colour follows the
# entity, never the rank).
# --------------------------------------------------------------------------

GROUP_ORDER = ["groupD", "groupC", "groupA"]

GROUP_META = {
    "groupD": {
        "code": "D",
        "label": "Nearo multipath",
        "series": "--series-1",
        "desc": "Nearo multipath selection over the full candidate set "
                "(20 relays, up to 10 active paths) with FEC/parity.",
    },
    "groupC": {
        "code": "C",
        "label": "Single optimized path",
        "series": "--series-2",
        "desc": "Direct path with one relay on standby until it fails "
                "(--relays=1 --no_augment).",
    },
    "groupA": {
        "code": "A",
        "label": "Stock single path",
        "series": "--series-3",
        "desc": "Genuinely minimal single path: one relay, direct path "
                "removed, no augmentation (--relays=1 --no_augment "
                "--no_direct).  --relays=0 is not supported by the harness; "
                "the flag is clamped to [1, 100].",
    },
}

SCENARIOS = ["loss20", "sweep", "direct_blackhole", "shared_uplink"]

SCENARIO_META = {
    "loss20": "Uniform 20% loss on every path, 24 s.",
    "sweep": "Shared uplink swept 9 → 15 → 30 → 9 Mbps at 6/12/18 s "
             "(1080p → 1440p → 4k → 1080p), 24 s.",
    "direct_blackhole": "The direct path never answers; the relays carry "
                        "the session from the first packet, 20 s.",
    "shared_uplink": "All relays behind one 9 Mbps home uplink: relay "
                     "bandwidth must not be summed, 20 s.",
}

# Ordinal scale used by the resolution step chart.
RES_ORDER = ["sd", "1080p", "1440p", "4k"]

# SVG geometry (viewBox units).  Full plots reserve right margin for direct
# end labels; small-multiple panels name their single series in the header.
PLOT_W, PLOT_H = 560, 300
M_FULL = {"l": 56, "r": 74, "t": 24, "b": 34}
M_PANEL = {"l": 50, "r": 14, "t": 20, "b": 30}
PANEL_W, PANEL_H = 364, 252

# Hover data is decimated to at most this many points per series so the
# inline <script> payload stays small; the polylines are drawn from the
# same arrays, so the crosshair snaps exactly onto the drawn line.
MAX_POINTS = 140

STATUS = {
    "pass": ("--status-good", "PASS"),
    "fail": ("--status-critical", "FAIL"),
}


# --------------------------------------------------------------------------
# Small helpers
# --------------------------------------------------------------------------

def esc(text):
    """Escape a string for use in HTML/SVG text or attribute values."""
    return html.escape(str(text), quote=True)


def fmt_int(value):
    return "{:,}".format(int(round(value)))


def fmt_fps(value):
    return "{:.1f}".format(value)


def fmt_pct(value):
    return "{:.0f}%".format(value * 100.0)


def mean(values):
    values = [v for v in values if v is not None]
    return sum(values) / len(values) if values else None


def high(values):
    values = [v for v in values if v is not None]
    return max(values) if values else None


def nice_step(span, target):
    """A 'nice' tick step (1/2/2.5/5 × 10^k) giving ~target ticks."""
    if span <= 0:
        return 1.0
    raw = span / float(target)
    power = 10.0 ** math.floor(math.log10(raw))
    for mult in (1.0, 2.0, 2.5, 5.0, 10.0):
        if raw <= mult * power + 1e-12:
            return mult * power
    return 10.0 * power


def ticks_from_zero(top, target):
    """Tick values 0..(just at or above top)."""
    step = nice_step(top, target)
    top_tick = math.ceil(top / step - 1e-9) * step
    return [i * step for i in range(int(round(top_tick / step)) + 1)]


def decimate(xs, ys, n=MAX_POINTS):
    """Evenly sample (xs, ys) to at most n points, keeping both ends."""
    if len(xs) <= n:
        return list(xs), list(ys)
    picked, last = [], -1
    for i in range(n):
        j = int(round(i * (len(xs) - 1) / float(n - 1)))
        if j > last:
            picked.append(j)
            last = j
    return [xs[j] for j in picked], [ys[j] for j in picked]


# --------------------------------------------------------------------------
# Reading the runs
# --------------------------------------------------------------------------

def find_runs(raw_dir):
    """Return {(group, scenario): run-dict} for every *.json under raw_dir."""
    runs = {}
    for root, _dirs, files in os.walk(raw_dir):
        for name in files:
            if not name.endswith(".json") or name == "run_config.json":
                continue
            path = os.path.join(root, name)
            rel = os.path.relpath(path, raw_dir)
            parts = rel.split(os.sep)
            group = parts[0] if len(parts) > 1 else "ungrouped"
            scenario = os.path.splitext(name)[0]
            try:
                with open(path, "r", encoding="utf-8") as handle:
                    data = json.load(handle)
            except (OSError, ValueError) as exc:
                print("warning: cannot read %s: %s" % (path, exc),
                      file=sys.stderr)
                continue
            # The JSON's own scenario field wins; the file name is the
            # fallback so misnamed runs still land somewhere sane.
            scenario = data.get("scenario") or scenario
            y4m = os.path.splitext(path)[0] + ".y4m"
            runs[(group, scenario)] = {
                "json": data,
                "path": path,
                "group": group,
                "scenario": scenario,
                "y4m": y4m if os.path.exists(y4m) else None,
            }
    return runs


def load_run_config(raw_dir):
    path = os.path.join(raw_dir, "run_config.json")
    if not os.path.exists(path):
        return None
    try:
        with open(path, "r", encoding="utf-8") as handle:
            return json.load(handle)
    except (OSError, ValueError) as exc:
        print("warning: cannot read %s: %s" % (path, exc), file=sys.stderr)
        return None


# --------------------------------------------------------------------------
# Per-run statistics for the comparison table
# --------------------------------------------------------------------------

def run_stats(data):
    timeline = data.get("timeline") or []
    steady = [s for s in timeline if s.get("time_ms", 0) >= 1000]
    pool = steady or timeline
    encoded = data.get("frames_encoded")
    displayed = data.get("frames_displayed")
    lost = data.get("packets_lost_on_wire") or 0
    recovered = data.get("packets_recovered_by_parity") or 0
    checks = data.get("checks") or []
    resolutions = [s.get("resolution") for s in timeline
                   if s.get("resolution") in RES_ORDER]
    return [
        ("Connect → first frame",
         data.get("connect_to_first_frame_s"),
         lambda v: "%.2f s" % v),
        ("First frame on path", data.get("first_frame_path"), None),
        ("Max active paths",
         data.get("max_active_paths") if timeline else None, str),
        ("Frames displayed",
         (displayed, encoded)
         if isinstance(displayed, int) and isinstance(encoded, int) else None,
         lambda v: "%d of %d encoded" % v),
        ("Avg display fps (after 1 s)",
         mean([s.get("display_fps_1s") for s in pool]), fmt_fps),
        ("Avg send rate (after 1 s)",
         mean([s.get("send_kbps_1s") for s in pool]), fmt_int),
        ("Peak send rate (100 ms)",
         high([s.get("send_kbps_100ms") for s in pool]), fmt_int),
        ("Avg parity overhead",
         mean([s.get("parity_kbps_1s") for s in pool]), fmt_int),
        ("Packets lost on wire", lost if timeline else None, fmt_int),
        ("Packets recovered by parity",
         recovered if timeline else None, fmt_int),
        ("Recovery ratio",
         recovered / float(lost) if (timeline and lost) else None, fmt_pct),
        ("Frames incomplete at receiver",
         data.get("frames_incomplete_at_receiver") if timeline else None,
         fmt_int),
        ("Final resolution", resolutions[-1] if resolutions else None, None),
        ("Checks passed",
         (data.get("checks_passed"), len(checks)) if checks else None,
         lambda v: "%d of %d" % v),
    ]


# --------------------------------------------------------------------------
# Inline SVG plots
# --------------------------------------------------------------------------

# Everything the hover/tooltip layer needs, one entry per plot.  Filled in
# while the SVG is generated; dumped into the single inline <script>.
PLOT_DATA = {}


class Series(object):
    """One line: name, palette slot (a CSS custom property), values, times.

    `short` is the direct end-label text (a few characters — the label must
    fit the reserved right margin; the legend carries the full name).
    """

    def __init__(self, name, css_var, ys, fmt="num", dashed=False, ref=False,
                 xs=None, short=None):
        self.name = name
        self.css_var = css_var          # e.g. "--series-1"
        self.xs = list(xs or [])        # x for each value, in seconds
        self.ys = ys                    # one value (or None) per x
        self.fmt = fmt                  # tooltip formatter key
        self.dashed = dashed
        self.ref = ref                  # reference line (capacity etc.)
        self.short = short or name


def align(series_list):
    """Put every series on one shared x grid (the union of its times).

    Runs of the same scenario normally share the 100 ms cadence, but a
    shorter or truncated run must not crash the report: a series that has
    no sample at a grid time simply carries None there.
    """
    times = sorted({t for s in series_list for t in s.xs})
    if not times:
        return [], [[] for _ in series_list]
    grids = []
    for s in series_list:
        lookup = dict(zip(s.xs, s.ys))
        grids.append([lookup.get(t) for t in times])
    return times, grids


def _unit_of(series_list):
    for key, unit in (("k", "kbps"), ("f", "fps"), ("p", "loss")):
        if any(s.fmt == key for s in series_list if not s.ref):
            return unit
    return ""


def _svg_open(pid, width, height, margin, ylab, xlab):
    pw, ph = width - margin["l"] - margin["r"], height - margin["t"] \
        - margin["b"]
    return [
        '<div class="viz-plot"><svg class="viz" data-plot="%s" '
        'viewBox="0 0 %d %d" role="img" aria-label="%s">' %
        (esc(pid), width, height, esc(ylab or "chart")),
        '<g class="plotroot" transform="translate(%d,%d)">' %
        (margin["l"], margin["t"]),
        '<rect class="plotbg" width="%d" height="%d"/>' % (pw, ph),
        '<text class="axunit" x="%d" y="-10">%s</text>' %
        (-margin["l"] + 2, esc(ylab or "")),
        '<text class="axunit" x="%d" y="%d" text-anchor="end">%s</text>' %
        (pw, ph + 30, esc(xlab)),
    ]


def render_plot(pid, series_list, yfmt=None, panel=False, shared_ymax=None):
    """One line plot: grid, axes, one polyline per series, hover payload.

    Every series is aligned onto a shared x grid first (see align), so
    runs of different lengths can share a chart.  Reference series (dashed,
    e.g. the capacity cap) are drawn under the data lines in the secondary
    ink colour and carry their value in the tooltip and table view, per the
    reference-line rule.
    """
    m = dict(M_PANEL if panel else M_FULL)
    w, h = (PANEL_W, PANEL_H) if panel else (PLOT_W, PLOT_H)
    xs, grid_ys = align(series_list)
    has_data = any(any(v is not None for v in ys) for ys in grid_ys)
    if not xs or not has_data:
        return _no_data(w, h)

    pw, ph = w - m["l"] - m["r"], h - m["t"] - m["b"]
    x_max = max(max(xs), 1e-9)
    x_ticks = [t for t in ticks_from_zero(x_max, 6) if t <= x_max + 1e-9]
    vals = [v for ys in grid_ys for v in ys if v is not None]
    y_ticks = ticks_from_zero(shared_ymax if shared_ymax else max(vals), 5)
    y_top = max(y_ticks)

    def X(v):
        return pw * (v / x_max)

    def Y(v):
        return ph - ph * (v / y_top) if y_top > 0 else ph

    out = _svg_open(pid, w, h, m, _unit_of(series_list), "time (s)")
    for value in y_ticks:
        y = Y(value)
        out.append('<line class="grid" y1="%.1f" y2="%.1f" x2="%d"/>' %
                   (y, y, pw))
        out.append('<text class="tick" x="%d" y="%.1f">%s</text>' %
                   (-8, y + 4, esc((yfmt or str)(value))))
    out.append('<line class="axis" y1="%d" y2="%d" x2="%d"/>' % (ph, ph, pw))
    for value in x_ticks:
        x = X(value)
        out.append('<text class="tick xtick" x="%.1f" y="%d">%s</text>' %
                   (x, ph + 20, esc("%g s" % round(value, 6))))
        out.append('<line class="tickmark" x1="%.1f" y1="%d" x2="%.1f" '
                   'y2="%d"/>' % (x, ph, x, ph + 4))

    # -- series (reference lines first, so data lines draw on top) --------
    order = sorted(range(len(series_list)),
                   key=lambda i: not series_list[i].ref)
    label_slots, payload_series = [], []
    dxs = None
    for i in order:
        s, grid_y = series_list[i], grid_ys[i]
        grid_x, grid_y = decimate(xs, grid_y)
        pts = [(X(x), Y(y)) for x, y in zip(grid_x, grid_y)
               if y is not None]
        if len(pts) >= 2:
            points = " ".join("%.1f,%.1f" % p for p in pts)
            style = "stroke:var(%s)" % s.css_var
            dash = ""
            if s.dashed:
                style += ";stroke-width:1.5"
                dash = ' stroke-dasharray="6 4"'
            out.append('<polyline class="ln" points="%s" style="%s"%s/>' %
                       (points, style, dash))
            if not s.ref and not panel:
                label_slots.append((pts[-1][1], s.short))
        elif len(pts) == 1:
            out.append('<circle class="dot" cx="%.1f" cy="%.1f" r="4" '
                       'style="fill:var(%s)"/>' % (pts[0] + (s.css_var,)))
        if any(v is not None for v in grid_y):
            payload_series.append({
                "n": s.name, "c": s.css_var, "f": s.fmt,
                "v": [None if v is None else round(v, 4) for v in grid_y],
            })
        dxs = grid_x
    PLOT_DATA[pid] = {
        "w": w, "h": h, "ml": m["l"], "pw": pw, "ph": ph,
        "x": [round(v, 3) for v in dxs],
        "x0": round(dxs[0], 3), "x1": round(dxs[-1], 3),
        "series": payload_series,
    }

    # -- direct end labels (identity only; values stay in axis + tooltip) -
    label_slots.sort(key=lambda t: t[0])  # by end-of-line y
    placed = []
    for _y, name in label_slots:
        y = _y
        while placed and y - placed[-1] < 13:
            y = placed[-1] + 13
        y = min(y, ph - 2)
        placed.append(y)
        out.append('<text class="endlab" x="%d" y="%.1f">%s</text>' %
                   (pw + 8, y + 4, esc(name)))

    out.append('<line class="crosshair" y2="%d" visibility="hidden"/>' % ph)
    out.append('<rect class="hit" width="%d" height="%d"/>' % (pw, ph))
    out.append("</g></svg></div>")
    return "\n".join(out)


def render_step_plot(pid, series_list):
    """Resolution over time as a step-after chart on the ordinal scale."""
    m = dict(M_FULL)
    w, h = PLOT_W, PLOT_H
    xs, grid_ys = align(series_list)
    has_data = any(any(v is not None for v in ys) for ys in grid_ys)
    if not xs or not has_data:
        return _no_data(w, h)
    pw, ph = w - m["l"] - m["r"], h - m["t"] - m["b"]
    x_max = max(max(xs), 1e-9)
    x_ticks = [t for t in ticks_from_zero(x_max, 6) if t <= x_max + 1e-9]
    y_top = (len(RES_ORDER) - 1) + 0.35

    def X(v):
        return pw * (v / x_max)

    def Y(v):
        return ph - ph * (v / y_top)

    out = _svg_open(pid, w, h, m, "resolution", "time (s)")
    for i, name in enumerate(RES_ORDER):
        y = Y(i)
        out.append('<line class="grid" y1="%.1f" y2="%.1f" x2="%d"/>' %
                   (y, y, pw))
        out.append('<text class="tick" x="%d" y="%.1f">%s</text>' %
                   (-8, y + 4, esc(name)))
    out.append('<line class="axis" y1="%d" y2="%d" x2="%d"/>' % (ph, ph, pw))
    for value in x_ticks:
        x = X(value)
        out.append('<text class="tick xtick" x="%.1f" y="%d">%s</text>' %
                   (x, ph + 20, esc("%g s" % round(value, 6))))
        out.append('<line class="tickmark" x1="%.1f" y1="%d" x2="%.1f" '
                   'y2="%d"/>' % (x, ph, x, ph + 4))

    order = sorted(range(len(series_list)),
                   key=lambda i: not series_list[i].ref)
    label_slots, payload_series = [], []
    dxs = None
    for i in order:
        s, grid_y = series_list[i], grid_ys[i]
        grid_x, grid_y = decimate(xs, grid_y)
        pts = [(X(x), Y(y)) for x, y in zip(grid_x, grid_y)
               if y is not None]
        if len(pts) >= 2:
            d = "M %.1f %.1f" % pts[0]
            for x, y in pts[1:]:
                d += " H %.1f V %.1f" % (x, y)
            out.append('<path class="ln" d="%s" style="stroke:var(%s)"/>' %
                       (d, s.css_var))
            label_slots.append((pts[-1][1], s.short))
        if any(v is not None for v in grid_y):
            payload_series.append({
                "n": s.name, "c": s.css_var, "f": "r",
                "v": [None if v is None else int(round(v)) for v in grid_y],
            })
        dxs = grid_x
    PLOT_DATA[pid] = {
        "w": w, "h": h, "ml": m["l"], "pw": pw, "ph": ph,
        "x": [round(v, 3) for v in dxs],
        "x0": round(dxs[0], 3), "x1": round(dxs[-1], 3),
        "series": payload_series,
    }

    label_slots.sort(key=lambda t: t[0])  # by end-of-line y
    placed = []
    for _y, name in label_slots:
        y = _y
        while placed and y - placed[-1] < 13:
            y = placed[-1] + 13
        y = min(y, ph - 2)
        placed.append(y)
        out.append('<text class="endlab" x="%d" y="%.1f">%s</text>' %
                   (pw + 8, y + 4, esc(name)))

    out.append('<line class="crosshair" y2="%d" visibility="hidden"/>' % ph)
    out.append('<rect class="hit" width="%d" height="%d"/>' % (pw, ph))
    out.append("</g></svg></div>")
    return "\n".join(out)


def _no_data(w, h):
    return ('<div class="viz-plot"><svg class="viz" viewBox="0 0 %d %d" '
            'role="img" aria-label="no data"><text class="nodata" x="%d" '
            'y="%d">no data for this run</text></svg></div>' %
            (w, h, w / 2.0, h / 2.0))


def legend(items):
    """items: (css_var, name, dashed)."""
    cells = []
    for css_var, name, dashed in items:
        cls = "key dashed" if dashed else "key"
        cells.append('<span class="item"><span class="%s" '
                     'style="--c:var(%s)"></span>%s</span>' %
                     (cls, css_var, esc(name)))
    return '<div class="legend">%s</div>' % "".join(cells)


# --------------------------------------------------------------------------
# Chart builders per scenario
# --------------------------------------------------------------------------

def timeline_series(data, group):
    """The chart data sets for one run, or None when there is no timeline."""
    timeline = data.get("timeline") or []
    if not timeline:
        return None
    xs = [s.get("time_ms", 0) / 1000.0 for s in timeline]

    def col(key):
        return [s.get(key) for s in timeline]

    meta = GROUP_META.get(group, {})
    name = "%s (%s)" % (meta.get("label", group), meta.get("code", "?"))
    var = meta.get("series", "--ink-2")
    code = meta.get("code", "?")
    return {
        "xs": xs,
        "send": Series(name, var, col("send_kbps_1s"), fmt="k", xs=xs,
                       short=code),
        "cap": Series("aggregate capacity", "--ink-2",
                      col("media_rate_cap_kbps"), fmt="k",
                      dashed=True, ref=True, xs=xs),
        "fps": Series(name, var, col("display_fps_1s"), fmt="f", xs=xs, short=code),
        "res": Series(name, var,
                      [RES_ORDER.index(s["resolution"])
                       if s.get("resolution") in RES_ORDER else None
                       for s in timeline], fmt="r", xs=xs, short=code),
        "loss": Series(name, var, col("path_loss"), fmt="p", xs=xs, short=code),
        "parity": Series(name, var, col("parity_kbps_1s"), fmt="k", xs=xs, short=code),
    }


def _group_legend(groups):
    return legend([(GROUP_META[g]["series"],
                    "%s — %s" % (GROUP_META[g]["code"],
                                 GROUP_META[g]["label"]), False)
                   for g in groups])


def chart_card_a(scenario, per_group):
    """(a) Send rate vs aggregate capacity: one panel per group on a shared
    y scale, so the panels are directly comparable."""
    ymax = 0.0
    for series in per_group.values():
        if not series:
            continue
        vals = [v for v in series["send"].ys + series["cap"].ys
                if v is not None]
        if vals:
            ymax = max(ymax, max(vals))
    shared = max(ticks_from_zero(ymax or 1.0, 4))
    panels, pids = [], []
    for group in GROUP_ORDER:
        code = GROUP_META.get(group, {}).get("code", group)
        label = GROUP_META.get(group, {}).get("label", group)
        series = per_group.get(group)
        if not series:
            panels.append('<div class="panel"><div class="panelhead">'
                          "<strong>%s</strong> · %s</div>%s</div>" %
                          (esc(code), esc(label), _no_data(PANEL_W, PANEL_H)))
            continue
        pid = "a:%s:%s" % (scenario, group)
        svg = render_plot(pid, [series["cap"], series["send"]],
                          yfmt=fmt_int, panel=True, shared_ymax=shared)
        pids.append(pid)
        panels.append('<div class="panel"><div class="panelhead">'
                      "<strong>%s</strong> · %s</div>%s</div>" %
                      (esc(code), esc(label), svg))
    lg = _group_legend([g for g in GROUP_ORDER if per_group.get(g)])
    lg += ('<div class="legend"><span class="item">'
           '<span class="key dashed" style="--c:var(--ink-2)"></span>'
           "aggregate capacity (dashed)</span></div>")
    body = '<div class="panels">%s</div>' % "".join(panels)
    return _card("(a) Send rate vs aggregate capacity",
                 "send_kbps_1s against media_rate_cap_kbps; every panel on "
                 "the same y scale", body, lg, pids)


def chart_card_line(pid, title, subtitle, per_group, key, yfmt):
    """Charts with one line per group: (b) fps, (d) loss, (d) parity."""
    groups = [g for g in GROUP_ORDER
              if per_group.get(g)
              and any(v is not None for v in per_group[g][key].ys)]
    if not groups:
        return _card(title, subtitle, _no_data(PLOT_W, PLOT_H), "", [])
    series = [per_group[g][key] for g in groups]
    svg = render_plot(pid, series, yfmt=yfmt)
    return _card(title, subtitle, svg, _group_legend(groups), [pid])


def chart_card_step(scenario, per_group):
    groups = [g for g in GROUP_ORDER
              if per_group.get(g)
              and any(v is not None for v in per_group[g]["res"].ys)]
    if not groups:
        return _card("(c) Resolution over time", "encoder output resolution",
                     _no_data(PLOT_W, PLOT_H), "", [])
    pid = "c:%s" % scenario
    svg = render_step_plot(pid, [per_group[g]["res"] for g in groups])
    return _card("(c) Resolution over time",
                 "encoder output resolution per 100 ms sample (step chart)",
                 svg, _group_legend(groups), [pid])


def _card(title, subtitle, body, legend_html, pids):
    head = ["<h4>%s</h4>" % esc(title)]
    if subtitle:
        head.append('<p class="sub">%s</p>' % esc(subtitle))
    data = (' data-pids="%s"' % esc(",".join(pids))) if pids else ""
    return '<div class="card"%s>%s%s%s</div>' % (data, "".join(head),
                                                 legend_html, body)


# --------------------------------------------------------------------------
# Tables
# --------------------------------------------------------------------------

def checks_table(runs, scenarios):
    """PASS/FAIL per harness check, scenario × group, plus a count column."""
    names, seen = [], set()
    for group in GROUP_ORDER:
        for scenario in scenarios:
            run = runs.get((group, scenario))
            if not run:
                continue
            for check in run["json"].get("checks") or []:
                if check.get("name") not in seen:
                    seen.add(check.get("name"))
                    names.append(check.get("name"))
    rows = []
    for group in GROUP_ORDER:
        code = GROUP_META.get(group, {}).get("code", group)
        for scenario in scenarios:
            run = runs.get((group, scenario))
            if not run:
                cells = ['<td class="na">not run</td>'] * len(names)
                cells.append('<td class="num">&ndash;</td>')
            else:
                by_name = {c.get("name"): c
                           for c in run["json"].get("checks") or []}
                cells, passed = [], 0
                for name in names:
                    check = by_name.get(name)
                    if check is None:
                        cells.append('<td class="na">&ndash;</td>')
                        continue
                    ok = bool(check.get("passed"))
                    passed += 1 if ok else 0
                    var, word = STATUS["pass" if ok else "fail"]
                    cells.append(
                        '<td class="chk" style="--c:%s" title="%s">'
                        '<span class="mark" aria-hidden="true">%s</span>'
                        "%s</td>" %
                        (var, esc(check.get("detail", "")),
                         "&#10003;" if ok else "&#10007;", word))
                # the run's own total, not the matrix-wide union: a loss20
                # run only runs 5 checks, a sweep run runs 7
                cells.append('<td class="num">%d/%d</td>' %
                             (passed, len(run["json"].get("checks") or [])))
            rows.append("<tr><th>%s</th><td>%s</td>%s</tr>" %
                        (esc(code), esc(scenario), "".join(cells)))
    head = "".join("<th>%s</th>" % esc(n) for n in names)
    return ('<table class="tbl checks"><thead><tr><th>group</th>'
            "<th>scenario</th>%s<th>passed</th></tr></thead><tbody>%s"
            "</tbody></table>" % (head, "".join(rows)))


def comparison_table(runs, scenarios):
    """One compact table per scenario: metric rows, group columns."""
    blocks = []
    for scenario in scenarios:
        cols = [(g, runs.get((g, scenario))) for g in GROUP_ORDER]
        first = next((r for _g, r in cols if r), None)
        if first is None:
            continue
        labels = [row[0] for row in run_stats(first["json"])]
        rows = []
        for i, label in enumerate(labels):
            cells = []
            for _group, run in cols:
                if not run:
                    cells.append('<td class="na">&ndash;</td>')
                    continue
                _label, value, fmt_fn = run_stats(run["json"])[i]
                if value is None:
                    cells.append('<td class="na">&ndash;</td>')
                else:
                    text = fmt_fn(value) if fmt_fn else str(value)
                    cells.append("<td>%s</td>" % esc(text))
            rows.append("<tr><th>%s</th>%s</tr>" %
                        (esc(label), "".join(cells)))
        head = "".join(
            '<th><span class="gdot" style="--c:var(%s)"></span>%s</th>' %
            (GROUP_META[g]["series"], esc(GROUP_META[g]["code"]))
            for g, _r in cols)
        blocks.append(
            '<div class="cmp"><h4>%s</h4><table class="tbl">'
            "<thead><tr><th>metric</th>%s</tr></thead><tbody>%s</tbody>"
            "</table></div>" % (esc(scenario), head, "".join(rows)))
    return "\n".join(blocks)


def timeline_table(runs, scenario):
    """Collapsible table view backing the scenario's charts."""
    rows = []
    for group in GROUP_ORDER:
        run = runs.get((group, scenario))
        if not run:
            continue
        timeline = run["json"].get("timeline") or []
        if not timeline:
            continue
        xs = [s.get("time_ms", 0) / 1000.0 for s in timeline]
        code = GROUP_META.get(group, {}).get("code", group)
        _x, keep = decimate(xs, list(range(len(timeline))), 24)
        for i in keep:
            s = timeline[i]
            rows.append(
                "<tr><td>%s</td><td>%.1f</td><td>%s</td><td>%s</td>"
                "<td>%s</td><td>%s</td><td>%s</td><td>%s</td></tr>" %
                (esc(code), xs[i],
                 esc(fmt_int(s.get("send_kbps_1s") or 0)),
                 esc(fmt_int(s.get("media_rate_cap_kbps") or 0)),
                 esc(fmt_fps(s.get("display_fps_1s") or 0.0)),
                 esc(s.get("resolution") or "–"),
                 esc(fmt_int(s.get("parity_kbps_1s") or 0)),
                 esc(fmt_pct(s.get("path_loss") or 0.0))))
    if not rows:
        return ""
    return ('<details><summary>Table view (24 samples per group)</summary>'
            '<table class="tbl small"><thead><tr><th>group</th>'
            "<th>time (s)</th><th>send (kbps)</th><th>capacity (kbps)</th>"
            "<th>fps</th><th>resolution</th><th>parity (kbps)</th>"
            "<th>path loss</th></tr></thead><tbody>%s</tbody></table>"
            "</details>" % "".join(rows))


# --------------------------------------------------------------------------
# Page assembly
# --------------------------------------------------------------------------

CSS = """
:root { color-scheme: light; }
.viz-root {
  --page: #f9f9f9; --surface: #ffffff;
  --ink: #191919; --ink-2: #666666;
  --grid: #e7e7e7; --axis: #c2c2c2; --border: rgba(11,11,11,0.10);
  --series-1: #257de0; --series-2: #f47230; --series-3: #00b894;
  --status-good: #0aac23; --status-critical: #dc3c3d;
}
@media (prefers-color-scheme: dark) {
  :root:where(:not([data-theme="light"])) .viz-root {
    color-scheme: dark;
    --page: #0b0b0b; --surface: #191919;
    --ink: #efefef; --ink-2: #9c9c9c;
    --grid: #303030; --axis: #474747; --border: rgba(255,255,255,0.10);
    --series-1: #338ced; --series-2: #e76624; --series-3: #00a888;
    --status-good: #0aac23; --status-critical: #dc3c3d;
  }
}
:root[data-theme="dark"] .viz-root {
  color-scheme: dark;
  --page: #0b0b0b; --surface: #191919;
  --ink: #efefef; --ink-2: #9c9c9c;
  --grid: #303030; --axis: #474747; --border: rgba(255,255,255,0.10);
  --series-1: #338ced; --series-2: #e76624; --series-3: #00a888;
  --status-good: #0aac23; --status-critical: #dc3c3d;
}
.viz-root {
  margin: 0; background: var(--page); color: var(--ink);
  font: 15px/1.45 system-ui, -apple-system, "Segoe UI", sans-serif;
}
.wrap { max-width: 1180px; margin: 0 auto; padding: 24px 20px 80px; }
h1 { font-size: 26px; margin: 8px 0 4px; }
h2 { font-size: 20px; margin: 40px 0 10px; border-top: 1px solid var(--border);
     padding-top: 18px; }
h3 { font-size: 17px; margin: 24px 0 8px; }
h4 { font-size: 14px; margin: 0 0 2px; }
.sub { color: var(--ink-2); font-size: 12.5px; margin: 0 0 8px; }
.meta { color: var(--ink-2); font-size: 13px; }
.note { background: var(--surface); border: 1px solid var(--border);
        border-left: 4px solid var(--series-2); border-radius: 6px;
        padding: 10px 14px; margin: 14px 0; }
.card { background: var(--surface); border: 1px solid var(--border);
        border-radius: 8px; padding: 12px 14px; margin: 12px 0; }
.grid2 { display: grid; grid-template-columns: 1fr; gap: 4px; }
.panels { display: flex; gap: 10px; flex-wrap: wrap; }
.panel { flex: 1 1 30%; min-width: 300px; }
.panelhead { font-size: 12.5px; color: var(--ink-2); margin: 2px 0 0; }
.legend { display: flex; flex-wrap: wrap; gap: 4px 18px; margin: 2px 0 6px;
          font-size: 12.5px; color: var(--ink-2); }
.legend .item { display: inline-flex; align-items: center; gap: 7px; }
.legend .key { width: 18px; height: 0; border-top: 3px solid var(--c);
               border-radius: 2px; }
.legend .key.dashed { border-top-style: dashed; border-top-width: 2px; }
.gdot { display: inline-block; width: 9px; height: 9px; border-radius: 50%;
        background: var(--c); margin-right: 7px; }
.viz-plot { outline: none; border-radius: 6px; }
.viz-plot:focus-visible { box-shadow: 0 0 0 2px var(--series-1); }
svg.viz { display: block; width: 100%; height: auto; }
.plotbg { fill: var(--surface); }
.grid { stroke: var(--grid); stroke-width: 1; }
.axis, .tickmark { stroke: var(--axis); stroke-width: 1; }
.tick { fill: var(--ink-2); font-size: 11px; text-anchor: end;
        font-variant-numeric: tabular-nums; }
.tick.xtick { text-anchor: middle; }
.axunit { fill: var(--ink-2); font-size: 11.5px; }
.ln { fill: none; stroke-width: 2; stroke-linejoin: round;
      stroke-linecap: round; }
.dot { stroke: var(--surface); stroke-width: 2; }
.endlab { fill: var(--ink); font-size: 11.5px; font-weight: 600; }
.hit { fill: transparent; }
.nodata { fill: var(--ink-2); font-size: 13px; text-anchor: middle;
          dominant-baseline: middle; }
.crosshair { stroke: var(--axis); stroke-width: 1; }
.viz-tip { position: fixed; z-index: 10; background: var(--surface);
           border: 1px solid var(--border); border-radius: 6px;
           box-shadow: 0 4px 14px rgba(0,0,0,0.18); padding: 7px 10px;
           font-size: 12.5px; pointer-events: none; min-width: 150px; }
.viz-tip .t { color: var(--ink-2); margin-bottom: 4px; }
.viz-tip .row { display: flex; align-items: center; gap: 7px; margin: 2px 0; }
.viz-tip .k { width: 14px; height: 0; border-top: 3px solid var(--c);
              border-radius: 2px; }
.viz-tip .v { font-weight: 600; font-variant-numeric: tabular-nums; }
.viz-tip .n { color: var(--ink-2); }
table.tbl { border-collapse: collapse; width: 100%; font-size: 13px;
            background: var(--surface); border: 1px solid var(--border); }
.tbl th, .tbl td { padding: 6px 9px; text-align: left;
                   border-bottom: 1px solid var(--grid); }
.tbl thead th { color: var(--ink-2); font-weight: 600; font-size: 12px; }
.tbl tbody tr:last-child th, .tbl tbody tr:last-child td
  { border-bottom: none; }
.tbl td.num, .tbl td.chk, .tbl td.na { text-align: center;
  font-variant-numeric: tabular-nums; }
.tbl td.na { color: var(--ink-2); }
.tbl td.chk .mark { color: var(--c); margin-right: 5px; }
.tbl.small { font-size: 12px; }
.tbl.small th, .tbl.small td { padding: 4px 7px;
  font-variant-numeric: tabular-nums; }
details { margin: 8px 0; font-size: 13px; }
details summary { cursor: pointer; color: var(--ink-2); }
video { max-width: 100%; border-radius: 6px; background: var(--surface); }
.vidgrid { display: flex; flex-wrap: wrap; gap: 14px; }
.vidgrid figure { margin: 0; flex: 1 1 30%; min-width: 300px; }
.vidgrid figcaption { color: var(--ink-2); font-size: 12.5px; margin-top: 4px; }
.badge { display: inline-block; border: 1px solid var(--border);
         border-radius: 12px; padding: 1px 9px; font-size: 12px;
         color: var(--ink-2); background: var(--surface); margin-right: 6px; }
pre { background: var(--surface); border: 1px solid var(--border);
      border-radius: 6px; padding: 10px 12px; overflow-x: auto;
      font-size: 12.5px; }
code, pre { font-family: ui-monospace, SFMono-Regular, Menlo, Consolas,
            monospace; }
@media print { .viz-tip { display: none; } }
"""

JS = """
(function () {
  'use strict';
  var DATA = __PLOT_DATA__;
  var RES = __RES_ORDER__;
  var tip = document.createElement('div');
  tip.className = 'viz-tip';
  tip.hidden = true;
  document.body.appendChild(tip);

  function fmtVal(v, kind) {
    if (kind === 'k') return Math.round(v).toLocaleString('en-US') + ' kbps';
    if (kind === 'f') return v.toFixed(1) + ' fps';
    if (kind === 'p') return Math.round(v * 100) + ' %';
    if (kind === 'r') return RES[Math.round(v)] || String(v);
    return String(Math.round(v * 100) / 100);
  }
  function row(name, color, value, kind) {
    var r = document.createElement('div'); r.className = 'row';
    var k = document.createElement('span'); k.className = 'k';
    k.style.setProperty('--c', color);
    var v = document.createElement('span'); v.className = 'v';
    v.textContent = fmtVal(value, kind);
    var n = document.createElement('span'); n.className = 'n';
    n.textContent = name;
    r.appendChild(k); r.appendChild(v); r.appendChild(n);
    return r;
  }
  function setup(svg) {
    var d = DATA[svg.getAttribute('data-plot')];
    var root = svg.querySelector('.plotroot');
    if (!d || !root || !d.series.length || !d.x.length) return;
    var cross = root.querySelector('.crosshair');
    var wrap = svg.closest('.viz-plot') || svg;
    wrap.tabIndex = 0;
    wrap.setAttribute('role', 'application');
    wrap.setAttribute('aria-label',
      'chart; use left and right arrow keys to read values');
    var idx = -1;
    function show(i, cx, cy) {
      if (i < 0 || i >= d.x.length) return;
      idx = i;
      var x = d.ml + d.pw * ((d.x[i] - d.x0) / Math.max(d.x1 - d.x0, 1e-9));
      cross.setAttribute('x1', x); cross.setAttribute('x2', x);
      cross.setAttribute('visibility', 'visible');
      tip.textContent = '';
      var t = document.createElement('div'); t.className = 't';
      t.textContent = d.x[i].toFixed(1) + ' s';
      tip.appendChild(t);
      d.series.forEach(function (s) {
        if (i < s.v.length && s.v[i] !== null)
          tip.appendChild(row(s.n, s.c, s.v[i], s.f));
      });
      tip.hidden = false;
      var r = wrap.getBoundingClientRect();
      var tr = tip.getBoundingClientRect();
      var px, py;
      if (cx !== undefined) {
        px = (cx - r.left) > r.width - 240 ? r.left - tr.width - 10
                                           : cx + 14;
        py = cy !== undefined ? cy + 14 : r.top + 10;
      } else {
        px = r.right - tr.width - 10;
        py = r.top + 10;
      }
      px = Math.max(8, Math.min(px, window.innerWidth - tr.width - 8));
      tip.style.left = px + 'px';
      tip.style.top = Math.max(8, py) + 'px';
    }
    function hide() {
      idx = -1;
      cross.setAttribute('visibility', 'hidden');
      tip.hidden = true;
    }
    svg.addEventListener('pointermove', function (e) {
      var r = svg.getBoundingClientRect();
      var vx = (e.clientX - r.left) * (d.w / r.width) - d.ml;
      var t = d.x0 + (vx / Math.max(d.pw, 1e-9)) * (d.x1 - d.x0);
      var best = 0, bd = Infinity;
      for (var i = 0; i < d.x.length; i++) {
        var dd = Math.abs(d.x[i] - t);
        if (dd < bd) { bd = dd; best = i; }
      }
      show(best, e.clientX, e.clientY);
    });
    svg.addEventListener('pointerleave', hide);
    wrap.addEventListener('keydown', function (e) {
      if (e.key === 'ArrowRight') { show(Math.min(idx + 1, d.x.length - 1));
        e.preventDefault(); }
      else if (e.key === 'ArrowLeft') { show(Math.max(idx - 1, 0));
        e.preventDefault(); }
      else if (e.key === 'Home') { show(0); e.preventDefault(); }
      else if (e.key === 'End') { show(d.x.length - 1); e.preventDefault(); }
      else if (e.key === 'Escape') hide();
    });
    wrap.addEventListener('focus', function () {
      show(idx >= 0 ? idx : d.x.length - 1);
    });
    wrap.addEventListener('blur', hide);
  }
  document.querySelectorAll('svg.viz[data-plot]').forEach(setup);
})();
"""

THEME_JS = """
(function () {
  var btn = document.getElementById('theme-toggle');
  if (!btn) return;
  btn.addEventListener('click', function () {
    var root = document.documentElement;
    var cur = root.getAttribute('data-theme');
    var dark = window.matchMedia('(prefers-color-scheme: dark)').matches;
    var next = !cur ? (dark ? 'light' : 'dark')
                    : (cur === 'dark' ? 'light' : 'dark');
    if ((next === 'dark') === dark) root.removeAttribute('data-theme');
    else root.setAttribute('data-theme', next);
  });
})();
"""


def video_card(scenario, video_rel, config):
    src = "%s/%s.mp4" % (video_rel, scenario)
    caption = ["group D frame dump, 960x540 at 10 fps",
               "seed %s" % (config or {}).get("seed", "?")]
    report_dir = os.path.dirname(os.path.abspath(ARGS.out))
    path = os.path.join(report_dir, video_rel, scenario + ".mp4")
    if os.path.exists(path):
        caption.append("%s KB" % fmt_int(os.path.getsize(path) / 1024.0))
    return ('<figure><video controls preload="metadata" src="%s"></video>'
            "<figcaption><strong>%s</strong> · %s</figcaption></figure>" %
            (esc(src), esc(scenario), esc(" · ".join(caption))))


def scenario_section(scenario, runs, video_rel, config):
    per_group = {}
    for group in GROUP_ORDER:
        run = runs.get((group, scenario))
        per_group[group] = timeline_series(run["json"], group) if run else None
    parts = ['<section id="s-%s">' % esc(scenario),
             "<h3>%s</h3>" % esc(scenario),
             '<p class="sub">%s</p>' % esc(SCENARIO_META.get(scenario, ""))]
    cards = [
        chart_card_a(scenario, per_group),
        chart_card_line("b:%s" % scenario, "(b) Display fps over time",
                        "decoded frames displayed per second "
                        "(display_fps_1s)", per_group, "fps", fmt_fps),
        chart_card_step(scenario, per_group),
        chart_card_line("d1:%s" % scenario, "(d) Path loss over time",
                        "measured loss ratio on the selected paths "
                        "(path_loss, 0–1)", per_group, "loss", fmt_pct),
        chart_card_line("d2:%s" % scenario, "(d) Parity (FEC) overhead",
                        "parity packets sent, kbps (parity_kbps_1s)",
                        per_group, "parity", fmt_int),
    ]
    parts.append('<div class="grid2">%s</div>' % "".join(cards))
    if _video_exists(video_rel, scenario):
        parts.append('<div class="vidgrid">%s</div>' %
                     video_card(scenario, video_rel, config))
    table = timeline_table(runs, scenario)
    if table:
        parts.append(table)
    parts.append("</section>")
    return "\n".join(parts)


def _video_exists(video_rel, scenario):
    report_dir = os.path.dirname(os.path.abspath(ARGS.out))
    path = os.path.join(report_dir, video_rel, scenario + ".mp4")
    return os.path.exists(path)


def group_definitions(config):
    rows = []
    for group in GROUP_ORDER:
        meta = GROUP_META[group]
        flags, command = "", ""
        if config and group in (config.get("groups") or {}):
            flags = config["groups"][group].get("flags", "")
            command = config["groups"][group].get("command", "")
        rows.append(
            "<tr><th><span class='gdot' style='--c:var(%s)'></span>%s — %s"
            "</th><td>%s</td><td><code>%s</code></td><td><code>%s</code>"
            "</td></tr>" %
            (meta["series"], esc(meta["code"]), esc(meta["label"]),
             esc(meta["desc"]), esc(flags) or "–", esc(command) or "–"))
    return ('<table class="tbl"><thead><tr><th>group</th>'
            "<th>what it is</th><th>flags</th><th>command</th></tr></thead>"
            "<tbody>%s</tbody></table>" % "".join(rows))


def build_page(runs, config, video_rel, scenarios):
    now = datetime.now(timezone.utc).strftime("%Y-%m-%d %H:%M UTC")
    seed = (config or {}).get("seed", "7")
    duration = (config or {}).get("duration_policy",
                                  "scenario defaults (no --duration_ms)")
    n_runs = sum(1 for g, _s in runs if g in GROUP_ORDER)
    parts = ["<!DOCTYPE html><html lang='en'><head><meta charset='utf-8'>",
             "<meta name='viewport' content='width=device-width, "
             "initial-scale=1'>",
             "<title>Nearo multipath deliverable report</title>",
             "<style>%s</style></head>" % CSS,
             "<body><div class='viz-root'><div class='wrap'>",
             "<h1>Nearo multipath — deliverable report</h1>",
             "<p class='meta'>Generated %s · harness "
             "multipath_e2e_harness · seed %s · duration: %s · %d runs "
             "(3 groups × %d scenarios)</p>" %
             (esc(now), esc(str(seed)), esc(str(duration)), n_runs,
              len(scenarios)),
             "<p><button id='theme-toggle' class='badge' type='button'>"
             "toggle dark mode</button><span class='badge'>self-contained: "
             "inline SVG, no external libraries</span></p>",
             '<div class="note"><strong>Group B (LiveKit) is not '
             "included.</strong> It is intentionally out of scope for this "
             "deliverable and is not directly comparable: LiveKit is a "
             "separate production stack with its own transport, congestion "
             "control and simulcast policy, while the numbers and charts "
             "here come from the Nearo harness and its simulated network. "
             "A side-by-side number would compare two different measurement "
             "setups, not two path-selection strategies.</div>",
             "<h2>Comparison groups</h2>", group_definitions(config),
             "<h2>Acceptance checks per scenario</h2>",
             '<p class="sub">The harness&#39; own checks, at the unchanged '
             "acceptance thresholds. Groups A and C are degraded "
             "single-path configurations on purpose, so their failures are "
             "the comparison, not a defect.</p>",
             checks_table(runs, scenarios),
             "<h2>Groups D / C / A compared</h2>",
             comparison_table(runs, scenarios),
             "<h2>Per-scenario charts</h2>"]
    for scenario in scenarios:
        parts.append(scenario_section(scenario, runs, video_rel, config))
    parts += ["<h2>Videos</h2>",
              '<p class="sub">Decoded frames as displayed by the receiver '
              "in group D, dumped at 10 fps (960×540) and encoded with "
              "ffmpeg (libx264, yuv420p, crf 23). The clips live in "
              "<code>%s/</code> next to this report and are embedded with "
              "relative paths.</p>" % esc(video_rel)]
    vids = [video_card(s, video_rel, config) for s in scenarios
            if _video_exists(video_rel, s)]
    if vids:
        parts.append('<div class="vidgrid">%s</div>' % "".join(vids))
    else:
        parts.append("<p>No video dumps found.</p>")
    parts += ["<h2>How this report was made</h2>",
              "<pre>run_deliverables.sh\n"
              "  1. runs groups D/C/A × loss20/sweep/direct_blackhole/"
              "shared_uplink with --seed=%s\n"
              "  2. converts the group-D Y4M frame dumps to MP4 with ffmpeg"
              "\n     (libx264, yuv420p, crf 23)\n"
              "  3. calls make_report.py over the raw JSON to write this "
              "file</pre>" % esc(str(seed)),
              "<p class='meta'>Charts are plain SVG generated from the "
              "harness JSON (inline, HTML namespace). Hover a chart — or "
              "focus it and use the arrow keys — to read exact values; "
              "every chart also has a table view. Group B (LiveKit) is not "
              "included: see the note at the top.</p>",
              "</div></div>",
              "<script>%s</script>" % JS.replace(
                  "__PLOT_DATA__", _json_for_script(PLOT_DATA)).replace(
                  "__RES_ORDER__", _json_for_script(RES_ORDER)),
              "<script>%s</script>" % THEME_JS,
              "</body></html>"]
    return "\n".join(parts)


def _json_for_script(value):
    text = json.dumps(value, separators=(",", ":"), default=str)
    return text.replace("<", "\\u003c")


# --------------------------------------------------------------------------
# main
# --------------------------------------------------------------------------

ARGS = None


def main(argv=None):
    global ARGS
    parser = argparse.ArgumentParser(
        description="Build the self-contained multipath deliverable report.")
    parser.add_argument("--raw-dir", required=True,
                        help="directory of harness run outputs (scanned "
                             "recursively; first path level = group)")
    parser.add_argument("--out", required=True,
                        help="path of the report.html to write")
    parser.add_argument("--video-rel", default="video",
                        help="directory holding the MP4 clips, relative to "
                             "the report (default: video)")
    parser.add_argument("--require-groups", default="groupD",
                        help="comma-separated groups whose runs must exist "
                             "and pass every check (default: groupD; empty "
                             "string disables the requirement)")
    ARGS = parser.parse_args(argv)

    if not os.path.isdir(ARGS.raw_dir):
        print("error: raw dir does not exist: %s" % ARGS.raw_dir,
              file=sys.stderr)
        return 2
    runs = find_runs(ARGS.raw_dir)
    if not runs:
        print("error: no *.json run reports found under %s" % ARGS.raw_dir,
              file=sys.stderr)
        return 2
    config = load_run_config(ARGS.raw_dir)

    # Completeness: every group must cover every scenario any group ran.
    # Canonical scenario order first, then any unexpected ones by name.
    found = {s for (_g, s) in runs}
    scenarios = [s for s in SCENARIOS if s in found] + \
        sorted(found - set(SCENARIOS))
    missing = [(g, s) for g in GROUP_ORDER for s in scenarios
               if (g, s) not in runs]
    for group, scenario in missing:
        print("warning: missing run %s/%s" % (group, scenario),
              file=sys.stderr)

    page = build_page(runs, config, ARGS.video_rel, scenarios)
    out_dir = os.path.dirname(os.path.abspath(ARGS.out))
    if out_dir and not os.path.isdir(out_dir):
        os.makedirs(out_dir, exist_ok=True)
    with open(ARGS.out, "w", encoding="utf-8") as handle:
        handle.write(page)
    print("wrote %s (%s KB), %d runs, %d interactive plots" %
          (ARGS.out, fmt_int(os.path.getsize(ARGS.out) / 1024.0),
           len(runs), len(PLOT_DATA)))

    status = 2 if missing else 0
    for group in [g for g in (ARGS.require_groups or "").split(",") if g]:
        for scenario in scenarios:
            run = runs.get((group, scenario))
            if not run:
                continue
            for check in run["json"].get("checks") or []:
                if not check.get("passed"):
                    print("REQUIRED-GROUP CHECK FAILED %s/%s: %s (%s)" %
                          (group, scenario, check.get("name"),
                           check.get("detail", "")), file=sys.stderr)
                    status = max(status, 3)
    return status


if __name__ == "__main__":
    sys.exit(main())
