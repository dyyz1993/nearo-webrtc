#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Build the 60 fps / loss sweep acceptance report (report-60fps.html).

Sibling of make_report.py: same page style, same palette, but the content is
the loss ladder that run_deliverables does not cover -- the `loss20` scenario
shape run at 30 and 60 fps across a loss ladder, plus a `--max_rtt_ms` run
that raises the relay candidate RTT ceiling.

Input is a directory of harness runs laid out however is convenient -- the
runs are identified by the fields the harness writes into every JSON report
(`fps`, `loss_ratio`, `max_rtt_ms`, `scenario`), not by their file names:

    raw/<anything>/loss20.json    a loss-ladder run (fps, loss, max_rtt_ms
                                  read from the JSON itself)
    raw/<anything>/sweep.json     a `sweep` scenario run

The report contains:

  * headline tiles: the highest loss each fps target survived with the 80%
    display bar intact, stated plainly (failures are never smoothed over),
  * a 30 vs 60 fps comparison per loss level (counts, displayed share,
    steady-window display fps, max frame gap, freezes, latency, checks),
  * a chart of displayed fps against loss ratio, one line per fps target,
  * a chart of displayed percentage against loss ratio, with the 80% bar
    drawn as a reference line,
  * the `--max_rtt_ms=500` ladder as its own section, compared against the
    default candidate RTT band at the same fps,
  * the `sweep` runs (resolution switching) at each fps target.

Everything is inlined: plain SVG polylines generated from the JSON, CSS in a
<style> block, and one <script> block carrying only the hover / tooltip
layer.  No external files, no libraries, no CDN links.  Standard library
only.  Python >= 3.8.

Usage:
  python3 make_report_60fps.py --raw-dir out/60fps-sweep/raw \
                               --out out/60fps-sweep/report-60fps.html \
                               [--seed 7] [--rtt500-ms 500]

Exit codes: 0 the report was written and every expected ladder run was
found; 2 a ladder run is missing (the report is still written, with the
gaps visible); 3 the raw dir does not exist or holds no runs.
"""

from __future__ import annotations

import argparse
import html
import json
import math
import os
import sys
from datetime import datetime, timezone

# The loss ladder the acceptance coverage runs (fractions, as passed to
# --loss).  Kept in one place so the tables, charts and the headline
# statement all walk the same grid.
LOSSES = [0.0, 0.05, 0.10, 0.15, 0.20, 0.30, 0.40, 0.50]

# The fps targets the ladder is run at, and the RTT ceiling section.
FPS_TARGETS = [30, 60]
DEFAULT_RTT_MS = 0  # The JSON writes 0 when the default band was used.

# Palette slots, the same values make_report.py uses (the validated default
# palette of the design system): slot 1 blue, slot 2 orange, slot 3 green.
# Colour follows the run configuration for the whole page:
#   blue   = 60 fps,            orange = 30 fps,
#   green  = the 30 fps run whose candidate RTT ceiling was raised.
SERIES_1 = "--series-1"
SERIES_2 = "--series-2"
SERIES_3 = "--series-3"

SERIES_BY_FPS = {30: SERIES_2, 60: SERIES_1}
NAME_BY_FPS = {30: "30 fps", 60: "60 fps"}

# SVG geometry, the same canvas make_report.py plots on.
PLOT_W, PLOT_H = 560, 300
M_FULL = {"l": 56, "r": 74, "t": 24, "b": 34}
M_PANEL = {"l": 50, "r": 14, "t": 20, "b": 30}
PANEL_W, PANEL_H = 364, 252

MAX_POINTS = 140

STATUS = {
    "pass": ("--status-good", "PASS"),
    "fail": ("--status-critical", "FAIL"),
}


# --------------------------------------------------------------------------
# Small helpers
# --------------------------------------------------------------------------

def esc(text):
    return html.escape(str(text), quote=True)


def fmt_int(value):
    return "{:,}".format(int(round(value)))


def fmt_fps(value):
    return "{:.1f}".format(value)


def fmt_pct1(value):
    """A 0-1 fraction as '98.7%'."""
    return "{:.1f}%".format(value * 100.0)


def fmt_ms(value):
    return "%s ms" % fmt_int(value)


def loss_label(loss):
    return "%g%%" % round(loss * 100.0, 6)


def nice_step(span, target):
    if span <= 0:
        return 1.0
    raw = span / float(target)
    power = 10.0 ** math.floor(math.log10(raw))
    for mult in (1.0, 2.0, 2.5, 5.0, 10.0):
        if raw <= mult * power + 1e-12:
            return mult * power
    return 10.0 * power


def ticks_from_zero(top, target):
    step = nice_step(top, target)
    top_tick = math.ceil(top / step - 1e-9) * step
    return [i * step for i in range(int(round(top_tick / step)) + 1)]


def mean(values):
    values = [v for v in values if v is not None]
    return sum(values) / len(values) if values else None


def check_by_name(data, name):
    for check in data.get("checks") or []:
        if check.get("name") == name:
            return check
    return None


def checks_passed(data):
    checks = data.get("checks") or []
    return (data.get("checks_passed"), len(checks)) if checks else (None, 0)


# --------------------------------------------------------------------------
# Reading the runs
# --------------------------------------------------------------------------

def load_runs(raw_dir):
    """Index every run by the configuration it declares in its own JSON.

    Returns (ladder, sweeps): `ladder` maps (fps, loss, max_rtt_ms) to the
    JSON dict of a `loss20`-shape run, `sweeps` maps fps to the JSON dict of
    a `sweep` run.  Later files win, so a re-run refreshes the report.
    """
    ladder, sweeps = {}, {}
    found = 0
    for root, _dirs, files in os.walk(raw_dir):
        for name in sorted(files):
            if not name.endswith(".json") or name == "run_config.json":
                continue
            path = os.path.join(root, name)
            try:
                with open(path, "r", encoding="utf-8") as handle:
                    data = json.load(handle)
            except (OSError, ValueError) as exc:
                print("warning: cannot read %s: %s" % (path, exc),
                      file=sys.stderr)
                continue
            found += 1
            scenario = data.get("scenario")
            fps = int(data.get("fps") or 0)
            loss = round(float(data.get("loss_ratio") or 0.0), 2)
            rtt = int(data.get("max_rtt_ms") or 0)
            if scenario == "sweep":
                sweeps[fps] = data
            else:
                ladder[(fps, loss, rtt)] = data
    return ladder, sweeps, found


# --------------------------------------------------------------------------
# Per-run metrics
# --------------------------------------------------------------------------

def run_metrics(data):
    """The ladder metrics for one run, from the harness's own definitions.

    The steady window is the harness's: every constant-resolution phase
    drops its first 500 ms (the keyframe restart), and the steady fps,
    gap, freeze and latency numbers come from what remains.  The display
    share is the harness check's own ratio: frames_displayed /
    frames_encoded.  `data` may be None (a run that never happened); the
    result is then all-None and renders as &ndash; everywhere.
    """
    if data is None:
        data = {}
    phases = data.get("phases") or []
    steady_frames = 0
    steady_span_ms = 0
    latency_weighted = 0.0
    for phase in phases:
        span = phase.get("to_ms", 0) - phase.get("from_ms", 0) - 500
        if span > 0:
            steady_span_ms += span
            steady_frames += phase.get("steady_frames", 0)
        frames = phase.get("steady_frames", 0)
        if frames > 0:
            latency_weighted += phase.get("steady_avg_latency_ms", 0.0) * frames
    captured = data.get("frames_captured")
    encoded = data.get("frames_encoded")
    displayed = data.get("frames_displayed")
    share = (displayed / float(encoded)) if isinstance(encoded, int) \
        and isinstance(displayed, int) and encoded > 0 else None
    passed, total = checks_passed(data)
    bar = check_by_name(data, "display_follows_encode")
    return {
        "captured": captured,
        "encoded": encoded,
        "displayed": displayed,
        "share": share,
        "steady_fps": (steady_frames * 1000.0 / steady_span_ms)
        if steady_span_ms > 0 else None,
        "steady_frames": steady_frames,
        "max_gap_ms": max([p.get("steady_max_gap_ms", 0) for p in phases],
                          default=None),
        "freezes": sum(p.get("steady_freezes", 0) for p in phases),
        "hitches": sum(p.get("steady_hitches", 0) for p in phases),
        "decoder_freezes": data.get("freeze_count_receiver"),
        "avg_latency_ms": (latency_weighted / steady_frames)
        if steady_frames > 0 else None,
        "p95_latency_ms": max([p.get("steady_p95_latency_ms", 0)
                               for p in phases], default=None),
        "bar_passed": bool(bar.get("passed")) if bar else None,
        "bar_detail": bar.get("detail", "") if bar else "",
        "checks_passed": passed,
        "checks_total": total,
        "all_checks": passed == total if passed is not None else None,
        "max_active_paths": data.get("max_active_paths"),
        "selection_rtt_span_ms": data.get("selection_rtt_span_ms"),
        "candidate_rtt_min_ms": data.get("candidate_rtt_min_ms"),
        "candidate_rtt_max_ms": data.get("candidate_rtt_max_ms"),
        "avg_active_paths": mean([s.get("active_paths")
                                  for s in data.get("timeline") or []]),
        "avg_frame_latency_ms": mean([s.get("frame_latency_ms")
                                      for s in data.get("timeline") or []
                                      if s.get("frame_latency_ms", 0) > 0]),
        "first_frame_s": data.get("connect_to_first_frame_s"),
    }


def ladder_table_rows(ladder, fps, rtt):
    """The metrics of one ladder in LOSSES order; missing runs come back as
    None so the tables and charts show the gap instead of inventing data."""
    rows = []
    for loss in LOSSES:
        data = ladder.get((fps, round(loss, 2), rtt))
        rows.append((loss, run_metrics(data) if data else None))
    return rows


def highest_survived(rows):
    """Highest loss whose run passed every check, and the failing levels.

    'Survived' is strict: every harness check of the run passed, not just
    the display bar.  The bar alone is reported separately either way.
    """
    best_all, best_bar, failed = None, None, []
    for loss, m in rows:
        if m is None:
            continue
        if m["all_checks"]:
            best_all = loss
        else:
            failed.append((loss, m))
        if m["bar_passed"]:
            best_bar = loss
    return best_all, best_bar, failed


# --------------------------------------------------------------------------
# Inline SVG line charts over the loss axis
# --------------------------------------------------------------------------

# Everything the hover/tooltip layer needs, one entry per plot.
PLOT_DATA = {}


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


def _no_data(w, h):
    return ('<div class="viz-plot"><svg class="viz" viewBox="0 0 %d %d" '
            'role="img" aria-label="no data"><text class="nodata" x="%d" '
            'y="%d">no data for this run</text></svg></div>' %
            (w, h, w / 2.0, h / 2.0))


def legend(items):
    cells = []
    for css_var, name, dashed in items:
        cls = "key dashed" if dashed else "key"
        cells.append('<span class="item"><span class="%s" '
                     'style="--c:var(%s)"></span>%s</span>' %
                     (cls, css_var, esc(name)))
    return '<div class="legend">%s</div>' % "".join(cells)


def render_loss_plot(pid, series_list, refs, panel=False, y_target=5,
                     x_top=50.0):
    """One line plot with loss (%) on x.

    series_list: [(name, css_var, fmt_key, [(x, y), ...]), ...] -- one entry
    per data series.  refs: [(label, y, fmt_key)] -- dashed horizontal
    reference lines (the 80% bar, the fps targets) drawn under the data in
    the secondary ink, and carried in the tooltip like make_report.py does.
    Every series shares the ladder's x grid, so missing runs leave a real
    hole in the line instead of a invented point.
    """
    m = dict(M_PANEL if panel else M_FULL)
    w, h = (PANEL_W, PANEL_H) if panel else (PLOT_W, PLOT_H)
    xs = sorted({x for _n, _c, _f, pts in series_list for x, _y in pts} |
                {x for _l, y, _f in refs for x in [0, x_top]})
    all_y = [y for _n, _c, _f, pts in series_list for _x, y in pts]
    all_y += [y for _l, y, _f in refs]
    if not all_y or all(v is None for v in all_y):
        return _no_data(w, h)

    pw, ph = w - m["l"] - m["r"], h - m["t"] - m["b"]
    y_max = max(v for v in all_y if v is not None)
    y_ticks = ticks_from_zero(y_max, y_target)
    y_top = max(y_ticks)
    x_ticks = ticks_from_zero(x_top, 5)

    def X(v):
        return pw * (v / x_top)

    def Y(v):
        return ph - ph * (v / y_top) if y_top > 0 else ph

    out = _svg_open(pid, w, h, m, _ylab_of(series_list, refs), "loss (%)")
    for value in y_ticks:
        y = Y(value)
        out.append('<line class="grid" y1="%.1f" y2="%.1f" x2="%d"/>' %
                   (y, y, pw))
        out.append('<text class="tick" x="%d" y="%.1f">%s</text>' %
                   (-8, y + 4, esc("%g" % round(value, 4))))
    out.append('<line class="axis" y1="%d" y2="%d" x2="%d"/>' % (ph, ph, pw))
    for value in x_ticks:
        x = X(value)
        out.append('<text class="tick xtick" x="%.1f" y="%d">%g</text>' %
                   (x, ph + 20, round(value, 4)))
        out.append('<line class="tickmark" x1="%.1f" y1="%d" x2="%.1f" '
                   'y2="%d"/>' % (x, ph, x, ph + 4))

    # Reference lines first, so the data lines draw on top.
    payload_series = []
    for label, y, fmt_key in refs:
        if y is None or y > y_top:
            continue
        out.append('<line class="refline" x1="0" x2="%d" y1="%.1f" '
                   'y2="%.1f"/>' % (pw, Y(y), Y(y)))
        out.append('<text class="reflabel" x="%d" y="%.1f">%s</text>' %
                   (pw - 4, Y(y) - 5, esc(label)))
        payload_series.append({
            "n": label, "c": "--ink-2", "f": fmt_key,
            "v": [y for _x in xs],
        })

    label_slots = []
    for name, css_var, fmt_key, pts in series_list:
        grid_y = []
        lookup = dict(pts)
        for x in xs:
            grid_y.append(lookup.get(x))
        marks = [(X(x), Y(y)) for x, y in pts if y is not None]
        if len(marks) >= 2:
            points = " ".join("%.1f,%.1f" % p for p in marks)
            out.append('<polyline class="ln" points="%s" '
                       'style="stroke:var(%s)"/>' % (points, css_var))
            # Full-size plots name the lines at their ends; the small
            # multiples have no right margin for that (the panel head
            # names the series, like make_report.py's panels).
            if not panel:
                label_slots.append((marks[-1][1], name))
        for x, y in pts:
            if y is not None:
                out.append('<circle class="dot" cx="%.1f" cy="%.1f" r="3" '
                           'style="fill:var(%s)"/>' % (X(x), Y(y), css_var))
        if any(v is not None for v in grid_y):
            payload_series.append({
                "n": name, "c": css_var, "f": fmt_key,
                "v": [None if v is None else round(v, 4) for v in grid_y],
            })
    PLOT_DATA[pid] = {
        "w": w, "h": h, "ml": m["l"], "pw": pw, "ph": ph,
        "x": [round(v, 3) for v in xs], "xu": "% loss",
        "x0": round(xs[0], 3), "x1": round(xs[-1], 3),
        "series": payload_series,
    }

    # Direct end labels: identity never rides on colour alone.
    label_slots.sort(key=lambda t: t[0])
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


def _ylab_of(series_list, refs):
    for key, unit in (("f", "display fps"), ("P", "% of encoded frames"),
                      ("ms", "ms"), ("i", "paths")):
        if any(s[2] == key for s in series_list):
            return unit
    return ""


def _card(title, subtitle, body, legend_html, pids):
    head = ["<h4>%s</h4>" % esc(title)]
    if subtitle:
        head.append('<p class="sub">%s</p>' % esc(subtitle))
    data = (' data-pids="%s"' % esc(",".join(pids))) if pids else ""
    return '<div class="card"%s>%s%s%s</div>' % (data, "".join(head),
                                                 legend_html, body)


def chart_card(pid, title, subtitle, series_list, refs, panel=False,
               y_target=5):
    if panel:
        svg = render_loss_plot(pid, series_list, refs, panel=True,
                               y_target=y_target)
        return _card(title, subtitle, svg, "", [pid])
    svg = render_loss_plot(pid, series_list, refs, y_target=y_target)
    lg = legend([(css_var, name, False)
                 for name, css_var, _f, _pts in series_list])
    lg += legend([("--ink-2", name, True) for name, _y, _f in refs])
    return _card(title, subtitle, svg, lg, [pid])


# --------------------------------------------------------------------------
# Tables
# --------------------------------------------------------------------------

def fmt_or_na(value, fmt_fn):
    if value is None:
        return '<td class="na">&ndash;</td>'
    return "<td>%s</td>" % esc(fmt_fn(value))


def bar_cell(metric):
    if metric is None or metric["bar_passed"] is None:
        return '<td class="na">&ndash;</td>'
    var, word = STATUS["pass" if metric["bar_passed"] else "fail"]
    return ('<td class="chk" style="--c:%s" title="%s">'
            '<span class="mark" aria-hidden="true">%s</span>%s</td>' %
            (var, esc(metric["bar_detail"]),
             "&#10003;" if metric["bar_passed"] else "&#10007;", word))


def checks_cell(metric):
    if metric is None or metric["checks_passed"] is None:
        return '<td class="na">&ndash;</td>'
    ok = metric["all_checks"]
    var, _word = STATUS["pass" if ok else "fail"]
    text = "%d/%d" % (metric["checks_passed"], metric["checks_total"])
    return ('<td class="num" style="color:var(%s)">%s</td>' %
            (var, esc(text)))


def headline_table(ladders_by_fps):
    """30 vs 60 side by side, one row per loss level."""
    rows = []
    fmts = {"share": fmt_pct1, "steady_fps": fmt_fps, "avg_latency_ms": fmt_ms}
    for loss in LOSSES:
        cells = ['<th class="num">%s</th>' % esc(loss_label(loss))]
        for col in ("share", "steady_fps", "avg_latency_ms"):
            for fps in FPS_TARGETS:
                m = ladders_by_fps[fps].get(loss)
                cells.append(fmt_or_na(m[col], fmts[col]) if m else
                             '<td class="na">&ndash;</td>')
        for fps in FPS_TARGETS:
            m = ladders_by_fps[fps].get(loss)
            cells.append(bar_cell(m) if m else '<td class="na">&ndash;</td>')
        for fps in FPS_TARGETS:
            m = ladders_by_fps[fps].get(loss)
            cells.append(checks_cell(m) if m else
                         '<td class="na">&ndash;</td>')
        rows.append("<tr>%s</tr>" % "".join(cells))
    head = ('<tr><th rowspan="2">loss</th>'
            '<th colspan="2">displayed %% of encoded</th>'
            '<th colspan="2">display fps (steady)</th>'
            '<th colspan="2">avg latency</th>'
            '<th colspan="2">80%% bar</th>'
            '<th colspan="2">checks</th></tr>'
            '<tr>%s</tr>' %
            "".join("<th>30</th><th>60</th>" * 5))
    return ('<table class="tbl"><thead>%s</thead><tbody>%s</tbody></table>'
            % (head, "".join(rows)))


def detail_table(rows_30, rows_60):
    """Every recorded metric, one row per (fps target, loss level)."""
    cols = ["captured", "encoded", "displayed", "share", "steady_fps",
            "max_gap_ms", "freezes", "decoder_freezes", "avg_latency_ms",
            "p95_latency_ms", "_bar", "_checks"]
    fmts = {
        "captured": fmt_int, "encoded": fmt_int, "displayed": fmt_int,
        "share": fmt_pct1, "steady_fps": fmt_fps, "max_gap_ms": fmt_ms,
        "freezes": fmt_int, "decoder_freezes": fmt_int,
        "avg_latency_ms": fmt_ms, "p95_latency_ms": fmt_ms,
    }
    head = "".join("<th>%s</th>" % esc(t) for t in
                   ["target", "loss", "captured", "encoded", "displayed",
                    "displayed %", "fps (steady)", "max frame gap",
                    "freezes (&gt;100 ms)", "decoder freezes",
                    "avg latency", "p95 latency", "80% bar", "checks"])
    body = []
    for target, rows in (("30 fps", rows_30), ("60 fps", rows_60)):
        body.append('<tr class="grouprow"><th colspan="%d">%s ladder'
                    "</th></tr>" % (len(cols) + 2, esc(target)))
        for loss, m in rows:
            cells = ['<th>%s</th><th class="num">%s</th>' %
                     (esc(target), esc(loss_label(loss)))]
            if m is None:
                cells.append('<td class="na" colspan="%d">not run</td>' %
                             (len(cols) - 2))
            else:
                for col in cols[:-2]:
                    cells.append(fmt_or_na(m[col], fmts[col]))
                cells.append(bar_cell(m))
                cells.append(checks_cell(m))
            body.append("<tr>%s</tr>" % "".join(cells))
    return ('<table class="tbl small"><thead><tr>%s</tr></thead>'
            "<tbody>%s</tbody></table>" % (head, "".join(body)))


def rtt_table(rows_default, rows_rtt, rtt_ms):
    """The raised-ceiling ladder against the default band, same fps."""
    head = "".join("<th>%s</th>" % esc(t) for t in
                   ["loss", "displayed %", "", "display fps", "",
                    "avg latency", "", "freezes", "", "max active paths",
                    "", "selection RTT span", ""])
    body = []
    for (loss, dflt), (_loss, rtt) in zip(rows_default, rows_rtt):
        cells = ['<th class="num">%s</th>' % esc(loss_label(loss))]
        for col, fmt_fn in (("share", fmt_pct1), ("steady_fps", fmt_fps),
                            ("avg_latency_ms", fmt_ms), ("freezes", fmt_int)):
            cells.append(fmt_or_na(dflt[col], fmt_fn) if dflt else
                         '<td class="na">&ndash;</td>')
            cells.append(fmt_or_na(rtt[col], fmt_fn) if rtt else
                         '<td class="na">&ndash;</td>')
        for m in (dflt, rtt):
            cells.append(fmt_or_na(
                m["max_active_paths"], fmt_int) if m else
                '<td class="na">&ndash;</td>')
        cells.append(fmt_or_na(dflt["selection_rtt_span_ms"],
                               lambda v: "%g ms" % v) if dflt else
                     '<td class="na">&ndash;</td>')
        cells.append(fmt_or_na(rtt["selection_rtt_span_ms"],
                               lambda v: "%g ms" % v) if rtt else
                     '<td class="na">&ndash;</td>')
        body.append("<tr>%s</tr>" % "".join(cells))
    head = ('<tr><th rowspan="2">loss</th>'
            '<th colspan="2">displayed %%</th>'
            '<th colspan="2">display fps (steady)</th>'
            '<th colspan="2">avg latency</th>'
            '<th colspan="2">freezes</th>'
            '<th colspan="2">max active paths</th>'
            '<th colspan="2">selection RTT span</th></tr>'
            '<tr>%s</tr>' %
            "".join("<th>default</th><th>%g ms</th>" % rtt_ms for _ in
                    range(6)))
    return ('<table class="tbl"><thead>%s</thead><tbody>%s</tbody></table>'
            % (head, "".join(body)))


def sweep_table(sweeps):
    """The resolution switch checks of the sweep runs, per fps target."""
    if not sweeps:
        return "<p>No sweep runs found.</p>"
    rows = []
    for fps in sorted(sweeps):
        data = sweeps[fps]
        m = run_metrics(data)
        for check in data.get("switch_checks") or []:
            reached = check.get("reached_at_ms", -1)
            latency = check.get("latency_ms", -1)
            ok = reached >= 0 and 0 <= latency <= 1000
            var, word = STATUS["pass" if ok else "fail"]
            rows.append(
                '<tr><th>%d fps</th><td>%s</td><td>%s</td>'
                '<td class="num">%s</td>'
                '<td class="chk" style="--c:%s">%s</td></tr>' %
                (fps, esc(check.get("label", "")),
                 esc(check.get("expected", "?")),
                 ("shown at %s ms (%s ms)" % (fmt_int(reached),
                                              fmt_int(latency)))
                 if reached >= 0 else "never shown",
                 var, word))
        rows.append(
            '<tr><th>%d fps</th><td colspan="2">displayed</td>'
            '<td class="num">%s of %s encoded (%s)</td><td>%s</td></tr>' %
            (fps, fmt_int(m["displayed"] or 0), fmt_int(m["encoded"] or 0),
             fmt_pct1(m["share"]) if m["share"] is not None else "&ndash;",
             esc("%d/%d checks" % (m["checks_passed"], m["checks_total"]))))
    return ('<table class="tbl"><thead><tr><th>run</th><th>change</th>'
            "<th>expected</th><th>when shown</th><th>result</th></tr>"
            "</thead><tbody>%s</tbody></table>" % "".join(rows))


def phase_table(data, fps):
    """Per-resolution phases of one run (the sweep's switches)."""
    rows = []
    for phase in data.get("phases") or []:
        rows.append(
            "<tr><td>%d fps</td><td>%s</td><td>%.1f s</td><td>%s</td>"
            "<td>%s</td><td>%s</td><td>%s</td><td>%s</td></tr>" %
            (fps, esc(phase.get("resolution", "?")),
             (phase.get("to_ms", 0) - phase.get("from_ms", 0)) / 1000.0,
             fmt_int(phase.get("frames", 0)),
             fmt_fps(phase.get("steady_fps", 0.0)),
             fmt_int(phase.get("steady_freezes", 0)),
             fmt_ms(phase.get("steady_max_gap_ms", 0)),
             fmt_ms(phase.get("steady_avg_latency_ms", 0))))
    if not rows:
        return ""
    return ('<details><summary>Phase detail (one row per constant-'
            "resolution stretch)</summary>"
            '<table class="tbl small"><thead><tr><th>run</th>'
            "<th>resolution</th><th>span</th><th>frames</th>"
            "<th>fps (steady)</th><th>freezes</th><th>max gap</th>"
            "<th>avg latency</th></tr></thead><tbody>%s</tbody></table>"
            "</details>" % "".join(rows))


# --------------------------------------------------------------------------
# CSS + JS: the same sheet make_report.py ships, with stat tiles and the
# reference-line classes added.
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
.note.crit { border-left-color: var(--status-critical); }
.card { background: var(--surface); border: 1px solid var(--border);
        border-radius: 8px; padding: 12px 14px; margin: 12px 0; }
.grid2 { display: grid; grid-template-columns: 1fr 1fr; gap: 4px; }
.panels { display: flex; gap: 10px; flex-wrap: wrap; }
.panel { flex: 1 1 30%; min-width: 300px; }
.panelhead { font-size: 12.5px; color: var(--ink-2); margin: 2px 0 0; }
.legend { display: flex; flex-wrap: wrap; gap: 4px 18px; margin: 2px 0 6px;
          font-size: 12.5px; color: var(--ink-2); }
.legend .item { display: inline-flex; align-items: center; gap: 7px; }
.legend .key { width: 18px; height: 0; border-top: 3px solid var(--c);
               border-radius: 2px; }
.legend .key.dashed { border-top-style: dashed; border-top-width: 2px; }
.tiles { display: flex; gap: 12px; flex-wrap: wrap; margin: 14px 0; }
.tile { flex: 1 1 220px; background: var(--surface);
        border: 1px solid var(--border); border-radius: 8px;
        padding: 12px 14px; }
.tile .k { color: var(--ink-2); font-size: 12.5px; }
.tile .v { font-size: 26px; font-weight: 650; margin: 2px 0;
           font-variant-numeric: tabular-nums; }
.tile .d { color: var(--ink-2); font-size: 12.5px; }
.tile.good { border-left: 4px solid var(--status-good); }
.tile.bad { border-left: 4px solid var(--status-critical); }
.viz-plot { outline: none; border-radius: 6px; }
.viz-plot:focus-visible { box-shadow: 0 0 0 2px var(--series-1); }
svg.viz { display: block; width: 100%; height: auto; }
.plotbg { fill: var(--surface); }
.grid { stroke: var(--grid); stroke-width: 1; }
.axis, .tickmark { stroke: var(--axis); stroke-width: 1; }
.refline { stroke: var(--ink-2); stroke-width: 1.5;
           stroke-dasharray: 6 4; }
.reflabel { fill: var(--ink-2); font-size: 11px; text-anchor: end; }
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
.tbl td.num, .tbl td.chk, .tbl td.na, .tbl th.num { text-align: center;
  font-variant-numeric: tabular-nums; }
.tbl td.na { color: var(--ink-2); }
.tbl td.chk .mark { color: var(--c); margin-right: 5px; }
.tbl tbody tr.grouprow th { color: var(--ink-2); font-size: 12px;
  background: var(--page); text-align: left; }
.tbl.small { font-size: 12px; }
.tbl.small th, .tbl.small td { padding: 4px 7px;
  font-variant-numeric: tabular-nums; }
details { margin: 8px 0; font-size: 13px; }
details summary { cursor: pointer; color: var(--ink-2); }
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
  var tip = document.createElement('div');
  tip.className = 'viz-tip';
  tip.hidden = true;
  document.body.appendChild(tip);

  function fmtVal(v, kind) {
    if (kind === 'f') return v.toFixed(1) + ' fps';
    if (kind === 'P') return v.toFixed(1) + ' %';
    if (kind === 'ms') return Math.round(v) + ' ms';
    if (kind === 'i') return String(Math.round(v));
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
      t.textContent = 'loss ' + d.x[i] + ' %';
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


def _json_for_script(value):
    text = json.dumps(value, separators=(",", ":"), default=str)
    return text.replace("<", "\\u003c")


# --------------------------------------------------------------------------
# Page
# --------------------------------------------------------------------------

def tile(kind, label, value, detail):
    return ('<div class="tile %s"><div class="k">%s</div>'
            '<div class="v">%s</div><div class="d">%s</div></div>' %
            (kind, esc(label), esc(value), esc(detail)))


def survived_text(rows, label):
    best_all, best_bar, failed = highest_survived(rows)
    if best_bar is None:
        return tile("bad", label, "no loss level passed",
                    "the 80% display bar did not hold at any loss level run")
    worst_failed = ""
    if failed:
        worst = ["%s (%s displayed)" % (loss_label(l),
                                        fmt_pct1(m["share"])
                                        if m["share"] is not None else "?")
                 for l, m in failed]
        worst_failed = "fails the bar at: " + ", ".join(worst)
    if best_all == best_bar:
        return tile("good", label, loss_label(best_bar),
                    "highest loss with the 80% bar intact; "
                    "every harness check passed up to here. " + worst_failed)
    return tile("bad", label, loss_label(best_bar),
                "highest loss with the 80% bar intact, but other checks "
                "failed below that. " + worst_failed)


def ladder_chart_cards(ladders_by_fps, pid_prefix, panel=False):
    """The two loss-sweep charts: displayed fps and displayed share."""
    fps_series = []
    share_series = []
    for fps in FPS_TARGETS:
        rows = ladders_by_fps[fps]
        fmt_fps_key = "f"
        fps_pts = [(loss * 100.0, m["steady_fps"]) for loss, m in rows
                   if m and m["steady_fps"] is not None]
        share_pts = [(loss * 100.0, m["share"] * 100.0) for loss, m in rows
                     if m and m["share"] is not None]
        if fps_pts:
            fps_series.append((NAME_BY_FPS[fps], SERIES_BY_FPS[fps],
                               fmt_fps_key, fps_pts))
        if share_pts:
            share_series.append((NAME_BY_FPS[fps], SERIES_BY_FPS[fps],
                                 "P", share_pts))
    refs_fps = [(NAME_BY_FPS[fps] + " target", float(fps), "f")
                for fps in FPS_TARGETS]
    cards = [
        chart_card(pid_prefix + ":fps",
                   "Displayed fps against loss",
                   "steady-window display fps (constant-resolution phases "
                   "with the first 500 ms of each phase removed), one line "
                   "per fps target; dashed lines are the capture targets",
                   fps_series, refs_fps, panel=panel, y_target=8),
        chart_card(pid_prefix + ":share",
                   "Displayed share against loss",
                   "frames_displayed / frames_encoded, the ratio the "
                   "harness 80% acceptance bar gates, one line per fps "
                   "target; dashed line is the 80% bar",
                   share_series, [("80% bar", 80.0, "P")], panel=panel,
                   y_target=6),
    ]
    return cards


def build_page(ladder, sweeps, args):
    now = datetime.now(timezone.utc).strftime("%Y-%m-%d %H:%M UTC")
    rtt_ms = args.rtt500_ms

    rows_by_fps = {}
    ladders_by_fps = {}
    for fps in FPS_TARGETS:
        rows_by_fps[fps] = ladder_table_rows(ladder, fps, DEFAULT_RTT_MS)
        ladders_by_fps[fps] = {round(loss, 2): m for loss, m
                               in rows_by_fps[fps]}
    rows_rtt = ladder_table_rows(ladder, args.rtt500_fps, rtt_ms)
    rows_500_by_loss = {round(loss, 2): m for loss, m in rows_rtt}

    n_runs = len(ladder) + len(sweeps)
    parts = ["<!DOCTYPE html><html lang='en'><head><meta charset='utf-8'>",
             "<meta name='viewport' content='width=device-width, "
             "initial-scale=1'>",
             "<title>Nearo multipath — 60 fps and loss sweep report</title>",
             "<style>%s</style></head>" % CSS,
             "<body><div class='viz-root'><div class='wrap'>",
             "<h1>Nearo multipath — 60 fps and loss sweep</h1>",
             "<p class='meta'>Generated %s · harness multipath_e2e_harness "
             "· seed %s · the <code>loss20</code> scenario shape (24 s, no "
             "shared bottleneck) at a ladder of uniform loss levels · %d "
             "runs indexed</p>" %
             (esc(now), esc(str(args.seed)), n_runs),
             "<p><button id='theme-toggle' class='badge' type='button'>"
             "toggle dark mode</button><span class='badge'>self-contained: "
             "inline SVG, no external libraries</span> <span class='badge'>"
             "colour follows the run configuration: blue = 60 fps, "
             "orange = 30 fps, green = raised RTT ceiling</span></p>",
             "<h2>Headline</h2>",
             '<p class="sub">&ldquo;Survived&rdquo; means every harness '
             "check of the run passed; the tiles also say where the 80% "
             "display bar alone held.  Thresholds are the unchanged "
             "acceptance ones.</p>",
             "<div class='tiles'>"]
    for fps in FPS_TARGETS:
        parts.append(survived_text(rows_by_fps[fps],
                                   "%s — highest loss survived" %
                                   NAME_BY_FPS[fps]))
    parts.append(survived_text(rows_rtt,
                               "%s, --max_rtt_ms=%d — highest loss survived"
                               % (NAME_BY_FPS[args.rtt500_fps], rtt_ms)))
    top = max(LOSSES)
    for fps in FPS_TARGETS:
        m = ladders_by_fps[fps].get(round(top, 2))
        if m and m["share"] is not None:
            parts.append(tile(
                "good" if m["share"] >= 0.8 else "bad",
                "%s at the top of the ladder (%s loss)" %
                (NAME_BY_FPS[fps], loss_label(top)),
                fmt_pct1(m["share"]),
                "%s of %s encoded frames displayed" %
                (fmt_int(m["displayed"] or 0), fmt_int(m["encoded"] or 0))))
    parts.append("</div>")

    failures = []
    for fps in FPS_TARGETS:
        _best, _bar, failed = highest_survived(rows_by_fps[fps])
        for loss, m in failed:
            failures.append((fps, loss, m))
    if failures:
        lines = ["<strong>Where the checks fail.</strong> Listed plainly, "
                 "not smoothed over: <ul>"]
        for fps, loss, m in failures:
            failed_names = [c.get("name") for c in _checks_of(
                ladder.get((fps, round(loss, 2), DEFAULT_RTT_MS)))
                if not c.get("passed")]
            lines.append("<li>%s at %s loss: failed %s — %s displayed</li>"
                         % (NAME_BY_FPS[fps], loss_label(loss),
                            esc(", ".join(failed_names) or "?"),
                            fmt_pct1(m["share"])
                            if m["share"] is not None else "?"))
        lines.append("</ul>")
        parts.append('<div class="note crit">%s</div>' % "".join(lines))

    parts += ["<h2>30 fps vs 60 fps per loss level</h2>",
              '<p class="sub">One row per loss level, both fps targets side '
              "by side.  The full metric set per run follows in the detail "
              "table.</p>",
              headline_table(ladders_by_fps),
              detail_table(rows_by_fps[30], rows_by_fps[60]),
              '<div class="grid2">%s</div>' %
              "".join(ladder_chart_cards(rows_by_fps, "l"))]

    # -- sweep runs --------------------------------------------------------
    parts += ["<h2>Resolution sweep (1080p → 1440p → 4k → 1080p)</h2>",
              '<p class="sub">The <code>sweep</code> scenario: the shared '
              "uplink steps 9 → 15 → 30 → 9 Mbps at 6/12/18 s.  Confirms "
              "the resolution policy still works when the encoder runs at "
              "the ladder's fps target and the bitrates are higher.</p>",
              sweep_table(sweeps)]
    for fps in sorted(sweeps):
        parts.append(phase_table(sweeps[fps], fps))

    # -- raised RTT ceiling ------------------------------------------------
    parts += ["<h2>Raised candidate RTT ceiling (--max_rtt_ms=%d)</h2>" %
              rtt_ms,
              '<p class="sub">Same ladder, same fps (%d), but the 20 relay '
              "candidates are spread over the whole 40–%d ms range instead "
              "of the default 40–219 ms band (the far tier scales so at "
              "least one candidate sits at the ceiling).  Compared against "
              "the default band at the same loss levels.</p>" %
              (args.rtt500_fps, rtt_ms),
              rtt_table(rows_by_fps[args.rtt500_fps], rows_rtt, rtt_ms)]
    # `rtt_section` returns a ready chunk; append it whole (+= would splice
    # it into characters and the "\n".join at the end would wreck it).
    parts.append(rtt_section(ladder, rows_by_fps[args.rtt500_fps], rows_rtt,
                             rtt_ms, args))
    parts += ["<h2>How this report was made</h2>",
              "<pre>%s</pre>" % esc(args.command_note),
              "<p class='meta'>Definitions: <b>displayed %</b> = "
              "frames_displayed / frames_encoded, the ratio the harness "
              "<code>display_follows_encode</code> check gates at 80%; "
              "<b>fps (steady)</b> = steady-window display fps over the "
              "constant-resolution phases with each phase's first 500 ms "
              "(keyframe restart) removed; <b>max frame gap</b> = largest "
              "gap between displayed frames inside the steady window; "
              "<b>freezes</b> = steady gaps over 100 ms; <b>avg latency</b>"
              " = mean capture-to-display time of the steady frames; "
              "<b>decoder freezes</b> = the receiver's own freeze counter. "
              "Charts are plain SVG from the harness JSON (inline, HTML "
              "namespace); hover or focus a chart with the arrow keys to "
              "read exact values, and every chart's numbers are in the "
              "tables above.</p>",
              "</div></div>",
              "<script>%s</script>" % JS.replace(
                  "__PLOT_DATA__", _json_for_script(PLOT_DATA)),
              "<script>%s</script>" % THEME_JS,
              "</body></html>"]
    return "\n".join(parts)


def _checks_of(data):
    return (data or {}).get("checks") or []


def rtt_section(ladder, rows_default, rows_rtt, rtt_ms, args):
    """The narrative + charts of what the raised ceiling changes."""
    fps = args.rtt500_fps
    loss0_dflt = run_metrics(ladder.get((fps, 0.0, DEFAULT_RTT_MS)))
    loss0_rtt = run_metrics(ladder.get((fps, 0.0, rtt_ms)))

    def value_of(metric, field, fmt_fn):
        if not metric:
            return "?"
        v = metric.get(field)
        return fmt_fn(v) if v is not None else "?"

    lines = [
        "<li>Candidate RTTs: default band %s–%s ms vs %s–%s ms with the "
        "ceiling (as the candidates declare them).</li>" %
        (value_of(loss0_dflt, "candidate_rtt_min_ms", fmt_int),
         value_of(loss0_dflt, "candidate_rtt_max_ms", fmt_int),
         value_of(loss0_rtt, "candidate_rtt_min_ms", fmt_int),
         value_of(loss0_rtt, "candidate_rtt_max_ms", fmt_int)),
        "<li>Selection still finds a tight cluster: the RTT span of the "
        "paths in use at loss 0 is %s (default candidates) vs %s (raised "
        "ceiling).</li>" %
        (value_of(loss0_dflt, "selection_rtt_span_ms",
                  lambda v: "%g ms" % v),
         value_of(loss0_rtt, "selection_rtt_span_ms",
                  lambda v: "%g ms" % v)),
        "<li>Active paths at loss 0: max %s (default) vs %s (raised "
        "ceiling), average over the session %s vs %s.</li>" %
        (value_of(loss0_dflt, "max_active_paths", fmt_int),
         value_of(loss0_rtt, "max_active_paths", fmt_int),
         value_of(loss0_dflt, "avg_active_paths", lambda v: "%.1f" % v),
         value_of(loss0_rtt, "avg_active_paths", lambda v: "%.1f" % v)),
        "<li>Display fps at loss 0: %s (default) vs %s (raised ceiling); "
        "avg latency %s vs %s.</li>" %
        (value_of(loss0_dflt, "steady_fps", fmt_fps),
         value_of(loss0_rtt, "steady_fps", fmt_fps),
         value_of(loss0_dflt, "avg_latency_ms", fmt_ms),
         value_of(loss0_rtt, "avg_latency_ms", fmt_ms)),
    ]

    share_series = []
    latency_series = []
    active_series = []
    for name, rows, css_var in (("default RTTs", rows_default, SERIES_2),
                                ("--max_rtt_ms=%d" % rtt_ms, rows_rtt,
                                 SERIES_3)):
        share_pts = [(loss * 100.0, m["share"] * 100.0) for loss, m in rows
                     if m and m["share"] is not None]
        lat_pts = [(loss * 100.0, m["avg_latency_ms"]) for loss, m in rows
                   if m and m["avg_latency_ms"] is not None]
        act_pts = [(loss * 100.0, m["avg_active_paths"]) for loss, m in rows
                   if m and m["avg_active_paths"] is not None]
        if share_pts:
            share_series.append(("%s (%d fps)" % (name, fps), css_var, "P",
                                 share_pts))
        if lat_pts:
            latency_series.append(("%s (%d fps)" % (name, fps), css_var,
                                   "ms", lat_pts))
        if act_pts:
            active_series.append(("%s (%d fps)" % (name, fps), css_var, "i",
                                  act_pts))

    panels = ['<div class="panel"><div class="panelhead">displayed '
              '%%</div>%s</div>' % render_loss_plot(
                  "rtt:share", share_series, [("80% bar", 80.0, "P")],
                  panel=True, y_target=4),
              '<div class="panel"><div class="panelhead">avg latency</div>'
              "%s</div>" % render_loss_plot("rtt:lat", latency_series, [],
                                            panel=True, y_target=4),
              '<div class="panel"><div class="panelhead">avg active '
              "paths</div>%s</div>" % render_loss_plot(
                  "rtt:active", active_series, [], panel=True, y_target=4)]
    lg = legend([(SERIES_2, "%d fps, default RTTs" % fps, False),
                 (SERIES_3, "%d fps, --max_rtt_ms=%d" % (fps, rtt_ms),
                  False)])
    return ("".join(['<div class="note"><strong>What changes.</strong><ul>'
                     "%s</ul></div>" % "".join(lines),
                     '<div class="card" data-pids="rtt:share,rtt:lat,'
                     'rtt:active"><h4>The raised ceiling across the '
                     "ladder</h4><p class=\"sub\">displayed share, average "
                     "latency and average active paths against loss, one "
                     "line per candidate RTT configuration</p>%s%s</div>"
                     % (lg, '<div class="panels">%s</div>' % "".join(
                         panels))]))


# --------------------------------------------------------------------------
# main
# --------------------------------------------------------------------------

ARGS = None


def main(argv=None):
    global ARGS
    parser = argparse.ArgumentParser(
        description="Build the 60 fps / loss sweep multipath report.")
    parser.add_argument("--raw-dir", required=True,
                        help="directory of harness run outputs (scanned "
                             "recursively; runs identified by their JSON "
                             "fields)")
    parser.add_argument("--out", required=True,
                        help="path of the report-60fps.html to write")
    parser.add_argument("--seed", type=int, default=7,
                        help="seed the runs used (for the provenance line)")
    parser.add_argument("--rtt500-ms", type=int, default=500,
                        help="the candidate RTT ceiling of the RTT section "
                             "(default: 500)")
    parser.add_argument("--rtt500-fps", type=int, default=30,
                        help="fps target of the RTT ceiling ladder "
                             "(default: 30)")
    parser.add_argument("--command-note", default="",
                        help="one-line description of how the runs were "
                             "made, shown verbatim in the provenance block")
    ARGS = parser.parse_args(argv)

    if not os.path.isdir(ARGS.raw_dir):
        print("error: raw dir does not exist: %s" % ARGS.raw_dir,
              file=sys.stderr)
        return 3
    ladder, sweeps, n_found = load_runs(ARGS.raw_dir)
    if not ladder and not sweeps:
        print("error: no run JSONs found under %s" % ARGS.raw_dir,
              file=sys.stderr)
        return 3

    # Completeness: every ladder slot both fps targets (default RTTs) and
    # the raised-ceiling ladder must be present, plus a sweep per target.
    missing = []
    for fps in FPS_TARGETS:
        for loss in LOSSES:
            if (fps, round(loss, 2), DEFAULT_RTT_MS) not in ladder:
                missing.append("loss20 fps=%d loss=%g" % (fps, loss))
    for loss in LOSSES:
        if (ARGS.rtt500_fps, round(loss, 2), ARGS.rtt500_ms) not in ladder:
            missing.append("loss20 fps=%d loss=%g max_rtt_ms=%d" %
                           (ARGS.rtt500_fps, loss, ARGS.rtt500_ms))
    for fps in FPS_TARGETS:
        if fps not in sweeps:
            missing.append("sweep fps=%d" % fps)
    for entry in missing:
        print("warning: missing run %s" % entry, file=sys.stderr)

    if not ARGS.command_note:
        ARGS.command_note = (
            "multipath_e2e_harness --seed=%d\n"
            "  ladder      : loss20 --fps=<30|60> --loss=<0 .. 0.5>\n"
            "  rtt ceiling : loss20 --fps=%d --loss=<0 .. 0.5> "
            "--max_rtt_ms=%d\n"
            "  sweep       : sweep --fps=<30|60>  (1080p -> 1440p -> 4k "
            "-> 1080p)" % (ARGS.seed, ARGS.rtt500_fps, ARGS.rtt500_ms))

    page = build_page(ladder, sweeps, ARGS)
    out_dir = os.path.dirname(os.path.abspath(ARGS.out))
    if out_dir and not os.path.isdir(out_dir):
        os.makedirs(out_dir, exist_ok=True)
    with open(ARGS.out, "w", encoding="utf-8") as handle:
        handle.write(page)
    print("wrote %s (%s KB), %d ladder runs, %d sweeps, %d plots" %
          (ARGS.out, "{:,}".format(int(os.path.getsize(ARGS.out) / 1024.0)),
           len(ladder), len(sweeps), len(PLOT_DATA)))
    return 2 if missing else 0


if __name__ == "__main__":
    sys.exit(main())
