#!/usr/bin/env python3
"""Build the Chinese analysis page from the recorded harness JSON."""

import json
import os

ROOT = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(ROOT)
MAIN = os.path.join(REPO, "docs", "multipath-report", "raw")
FPS = os.path.join(REPO, "docs", "multipath-report-60fps", "raw")

GROUPS = [
    ("D", "多路径", "#1d4e89"),
    ("C", "单路优化", "#c47b17"),
    ("A", "单路基线", "#6b7280"),
]
SCENARIOS = [
    ("loss20", "20% 均匀丢包"),
    ("sweep", "分辨率切换"),
    ("shared_uplink", "共享上行"),
    ("direct_blackhole", "直连中断"),
]
RES_RANK = {"720p": 1, "1080p": 2, "1440p": 3, "4k": 4, "4K": 4}


def load(path):
    with open(path) as f:
        return json.load(f)


def mean(values):
    values = [v for v in values if v is not None]
    return sum(values) / len(values) if values else 0.0


def path_series(report):
    by_time = {}
    for sample in report.get("paths") or []:
        if not sample.get("active"):
            continue
        by_time.setdefault(sample["time_ms"], []).append(sample)
    times = sorted(by_time)
    rtt, loss, bw = [], [], []
    for t in times:
        rows = by_time[t]
        rtt.append((t, mean([p["rtt_ms"] for p in rows])))
        loss.append((t, mean([p["loss_ratio"] for p in rows]) * 100))
        bw.append((t, sum(p["bandwidth_kbps"] for p in rows)))
    return rtt, loss, bw


def timeline(report, key, scale=1.0):
    out = []
    for sample in report["timeline"]:
        value = sample.get(key)
        if value is None:
            continue
        if key == "resolution":
            out.append((sample["time_ms"], RES_RANK.get(value, 0)))
        else:
            out.append((sample["time_ms"], value * scale))
    return out


def settled_resolution(report):
    return report["timeline"][-1]["resolution"] if report["timeline"] else ""


def avg_after(report, key, start_ms=1000):
    vals = [s[key] for s in report["timeline"] if s["time_ms"] >= start_ms]
    return mean(vals)


def svg_chart(series, y_label, y_max=None, height=210):
    width = 920
    left, right, top, bottom = 52, 16, 12, 28
    plot_w = width - left - right
    plot_h = height - top - bottom
    points = [pt for _, _, pts in series for pt in pts]
    if not points:
        return "<p class='muted'>这一项没有记录。</p>"
    t0 = min(p[0] for p in points)
    t1 = max(p[0] for p in points)
    if t1 <= t0:
        t1 = t0 + 1
    vmax = y_max if y_max is not None else max(p[1] for p in points)
    if vmax <= 0:
        vmax = 1
    vmax *= 1.08

    def xy(t, v):
        x = left + (t - t0) / (t1 - t0) * plot_w
        y = top + (1 - max(0, v) / vmax) * plot_h
        return x, y

    parts = [
        f'<svg viewBox="0 0 {width} {height}" role="img" aria-label="{y_label}">',
        f'<rect x="{left}" y="{top}" width="{plot_w}" height="{plot_h}" fill="#f8fafc"/>',
    ]
    for frac in (0, 0.5, 1):
        y = top + (1 - frac) * plot_h
        label = vmax * frac
        parts.append(
            f'<line x1="{left}" y1="{y:.1f}" x2="{left + plot_w}" y2="{y:.1f}" stroke="#e2e8f0"/>'
        )
        parts.append(
            f'<text x="{left - 6}" y="{y + 4:.1f}" text-anchor="end" font-size="11" fill="#64748b">{label:.0f}</text>'
        )
    for sec in range(0, int((t1 - t0) / 1000) + 1, 4):
        x = left + (sec * 1000) / (t1 - t0) * plot_w
        parts.append(
            f'<text x="{x:.1f}" y="{height - 8}" text-anchor="middle" font-size="11" fill="#64748b">{sec}s</text>'
        )
    for name, color, pts in series:
        if len(pts) < 2:
            continue
        d = " ".join(
            f"{'M' if i == 0 else 'L'}{xy(t, v)[0]:.1f},{xy(t, v)[1]:.1f}"
            for i, (t, v) in enumerate(pts)
        )
        parts.append(
            f'<path d="{d}" fill="none" stroke="{color}" stroke-width="2"/>'
        )
    parts.append("</svg>")
    legend = " ".join(
        f'<span><i style="background:{color}"></i>{name}</span>' for name, color, _ in series
    )
    return f'<div class="legend">{legend}</div>' + "".join(parts)


def fmt(value, digits=1):
    return f"{value:.{digits}f}"


def scenario_block(scenario, title):
    reports = {}
    for gid, _, _ in GROUPS:
        reports[gid] = load(os.path.join(MAIN, f"group{gid}", scenario, f"{scenario}.json"))

    net_loss = []
    net_rtt = []
    fps = []
    res = []
    parity = []
    design = []
    send = []
    cap = []
    rows = []
    for gid, name, color in GROUPS:
        report = reports[gid]
        rtt, loss, _bw = path_series(report)
        net_loss.append((name, color, timeline(report, "path_loss", 100)))
        net_rtt.append((name, color, rtt))
        fps.append((name, color, timeline(report, "display_fps_1s")))
        res.append((name, color, timeline(report, "resolution")))
        parity.append((name, color, timeline(report, "parity_kbps_1s")))
        design.append((name, color, timeline(report, "erasure_design_loss", 100)))
        send.append((name, color, timeline(report, "send_kbps_1s")))
        cap.append((name, color, timeline(report, "aggregate_rate_kbps")))
        duration_s = report["timeline"][-1]["time_ms"] / 1000
        rows.append(
            "<tr>"
            f"<td>{name}</td>"
            f"<td>{fmt(avg_after(report, 'path_loss') * 100)}%</td>"
            f"<td>{fmt(mean([v for _, v in rtt]), 0)} ms</td>"
            f"<td>{fmt(avg_after(report, 'display_fps_1s'))}</td>"
            f"<td>{report['frames_displayed']} / {report['frames_encoded']}</td>"
            f"<td>{settled_resolution(report)}</td>"
            f"<td>{fmt(avg_after(report, 'parity_kbps_1s'), 0)}</td>"
            f"<td>{fmt(avg_after(report, 'send_kbps_1s'), 0)}</td>"
            f"<td>{fmt(avg_after(report, 'aggregate_rate_kbps'), 0)}</td>"
            f"<td>{fmt(report['frames_displayed'] / duration_s)}</td>"
            "</tr>"
        )

    video = {
        "loss20": "loss20-1080p.mp4",
        "sweep": "sweep-1080p.mp4",
        "shared_uplink": "shared_uplink-1080p.mp4",
        "direct_blackhole": "direct_blackhole-1080p.mp4",
    }[scenario]

    return f"""
<section class="scenario" id="{scenario}" hidden>
  <h2>{title}</h2>
  <p class="muted">三条线是三种策略。多路径是这次要看的方案；另外两条是单路对照。时间从接通后开始，每 100 ms 一个点。路径时延每秒采一次。</p>
  <video controls preload="metadata" src="/__cursor/assets/video/{video}"></video>
  <p class="muted">视频是多路径这一组接收端看到的画面。左边文字在滚动，右边是模拟文档页。</p>

  <h3>1. 网络情况</h3>
  <p>先看这一段时间里，实际走的路径丢包和时延怎么变。</p>
  <h4>路径丢包率（%）</h4>
  {svg_chart(net_loss, "丢包率", y_max=50)}
  <h4>活跃路径平均往返时延（ms）</h4>
  {svg_chart(net_rtt, "时延")}

  <h3>2. 策略表现</h3>
  <p>接收帧率是对方屏幕上这一秒实际显示了多少帧。画质用分辨率表示：1 为 720p，2 为 1080p，3 为 1440p，4 为 4K。</p>
  <h4>接收帧率</h4>
  {svg_chart(fps, "帧率", y_max=40)}
  <h4>当前画质</h4>
  {svg_chart(res, "分辨率档", y_max=4)}

  <h3>3. 参数变化</h3>
  <p>纠错开销是为了补丢包额外发出的数据。设计丢包率是发送端当时按多大的丢包在准备纠错。重传和探测也画在发送构成里，见下一节。</p>
  <h4>纠错码率（kbps）</h4>
  {svg_chart(parity, "纠错")}
  <h4>纠错设计丢包率（%）</h4>
  {svg_chart(design, "设计丢包", y_max=60)}
  <p class="note">这批记录没有运动模糊这个参数。画面里的运动来自左侧文字滚动。编码器的降噪开着，但没有按时间记下来，所以这里画不出来。</p>

  <h3>4. 带宽</h3>
  <h4>实际发送总码率（kbps，1 秒平均）</h4>
  {svg_chart(send, "发送")}
  <h4>当时可用的总带宽（kbps）</h4>
  {svg_chart(cap, "带宽")}

  <h3>这一段的平均情况</h3>
  <p class="muted">平均从接通后 1 秒算到结束，避开刚开始的探测。</p>
  <table>
    <thead><tr>
      <th>策略</th><th>平均丢包</th><th>平均时延</th><th>平均接收帧率</th>
      <th>显示 / 编码</th><th>结束画质</th><th>平均纠错 kbps</th>
      <th>平均发送 kbps</th><th>平均可用带宽 kbps</th><th>全程显示帧率</th>
    </tr></thead>
    <tbody>{''.join(rows)}</tbody>
  </table>
</section>
"""


def fps_ladder():
    rows = []
    charts = []
    for fps, label in ((30, "30 帧"), (60, "60 帧")):
        series_fps = []
        series_loss = []
        for loss in ("0.00", "0.10", "0.20", "0.30", "0.40"):
            path = os.path.join(FPS, f"fps{fps}", f"loss_{loss}", "loss20.json")
            report = load(path)
            name = f"{label} 丢包 {int(float(loss) * 100)}%"
            color = {30: "#1d4e89", 60: "#0f766e"}[fps]
            if loss == "0.20":
                series_fps.append((name, color, timeline(report, "display_fps_1s")))
                series_loss.append((name, color, timeline(report, "path_loss", 100)))
            duration_s = (report.get("duration_ms") or report["timeline"][-1]["time_ms"]) / 1000
            rows.append(
                "<tr>"
                f"<td>{label}</td><td>{int(float(loss) * 100)}%</td>"
                f"<td>{fmt(report['frames_displayed'] / report['frames_captured'] * 100)}%</td>"
                f"<td>{fmt(report['frames_displayed'] / duration_s)}</td>"
                f"<td>{fmt(avg_after(report, 'display_fps_1s'))}</td>"
                f"<td>{settled_resolution(report)}</td>"
                f"<td>{fmt(avg_after(report, 'send_kbps_1s'), 0)}</td>"
                f"<td>{fmt(avg_after(report, 'parity_kbps_1s'), 0)}</td>"
                "</tr>"
            )
        charts.append((label, series_loss, series_fps))
    chart_html = []
    for label, series_loss, series_fps in charts:
        chart_html.append(f"<h4>{label}，20% 丢包时的路径丢包</h4>")
        chart_html.append(svg_chart(series_loss, "丢包", y_max=40))
        chart_html.append(f"<h4>{label}，20% 丢包时的接收帧率</h4>")
        chart_html.append(svg_chart(series_fps, "帧率", y_max=70))
    return f"""
<section class="scenario" id="fps" hidden>
  <h2>60 帧和丢包阶梯</h2>
  <p>这一组只有多路径，没有单路对照。用来看丢包升高以后，接收帧率和画质掉到哪里。</p>
  {''.join(chart_html)}
  <h3>平均情况</h3>
  <table>
    <thead><tr>
      <th>目标帧率</th><th>设定丢包</th><th>显示比例</th><th>全程显示帧率</th>
      <th>1 秒后平均接收帧率</th><th>结束画质</th><th>平均发送 kbps</th><th>平均纠错 kbps</th>
    </tr></thead>
    <tbody>{''.join(rows)}</tbody>
  </table>
</section>
"""


def main():
    buttons = "".join(
        f'<button type="button" data-target="{sid}">{title}</button>'
        for sid, title in SCENARIOS
    )
    buttons += '<button type="button" data-target="fps">60 帧丢包阶梯</button>'
    body = "".join(scenario_block(sid, title) for sid, title in SCENARIOS)
    body += fps_ladder()
    html = f"""<!DOCTYPE html>
<html lang="zh-CN">
<head>
  <meta charset="utf-8">
  <meta name="viewport" content="width=device-width, initial-scale=1">
  <title>Nearo 数据分析</title>
  <style>
    body {{ margin: 0; font: 16px/1.55 "Segoe UI", "PingFang SC", "Noto Sans SC", sans-serif; color: #1c2430; background: #f4f6f8; }}
    main {{ max-width: 980px; margin: 0 auto; padding: 28px 18px 64px; }}
    h1 {{ margin: 0 0 8px; font-size: 28px; }}
    h2 {{ margin: 8px 0 8px; }}
    h3 {{ margin: 28px 0 8px; }}
    h4 {{ margin: 16px 0 6px; font-size: 15px; }}
    a {{ color: #0f3d68; }}
    .tabs {{ display: flex; flex-wrap: wrap; gap: 8px; margin: 16px 0; }}
    button {{ border: 1px solid #cbd5e1; background: #fff; border-radius: 999px; padding: 6px 12px; cursor: pointer; }}
    button.on {{ background: #1d4e89; color: #fff; border-color: #1d4e89; }}
    svg {{ width: 100%; height: auto; background: #fff; border: 1px solid #e2e8f0; border-radius: 8px; }}
    table {{ width: 100%; border-collapse: collapse; background: #fff; font-size: 14px; }}
    th, td {{ border: 1px solid #dbe3ea; padding: 6px 8px; text-align: left; }}
    th {{ background: #eef3f7; }}
    video {{ width: 100%; background: #000; border-radius: 8px; }}
    .legend {{ display: flex; gap: 14px; margin: 4px 0; font-size: 13px; }}
    .legend i {{ display: inline-block; width: 10px; height: 10px; border-radius: 50%; margin-right: 4px; }}
    .muted {{ color: #64748b; }}
    .note {{ background: #fff; border: 1px solid #dbe3ea; border-radius: 8px; padding: 10px 12px; }}
  </style>
</head>
<body>
  <main>
    <p><a href="index.html">返回报告首页</a></p>
    <h1>数据分析</h1>
    <p>下面按时间看网络、帧率、画质、纠错和带宽。先选一个场景。数字来自已经跑完的仿真，seed 7。</p>
    <div class="tabs">{buttons}</div>
    {body}
  </main>
  <script>
    const buttons = document.querySelectorAll("button[data-target]");
    const sections = document.querySelectorAll(".scenario");
    function show(id) {{
      sections.forEach((section) => {{ section.hidden = section.id !== id; }});
      buttons.forEach((button) => {{ button.classList.toggle("on", button.dataset.target === id); }});
    }}
    buttons.forEach((button) => button.addEventListener("click", () => show(button.dataset.target)));
    show("loss20");
  </script>
</body>
</html>
"""
    out = os.path.join(ROOT, "analysis.html")
    with open(out, "w") as f:
        f.write(html)
    print(out, os.path.getsize(out))


if __name__ == "__main__":
    main()
