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


def rtt_band_group():
    """200–300 ms 延时专项测试（T2）。

    下面的每个数字都逐格抄自 T2 交付文件的实测结果表和协调方复跑记录
    （seed 7、30 fps、20% 丢包、关闭直连那一组），全部是 harness 的原始
    输出，不做估算，也不改任何验收门槛。T2 是测量任务：显示比例只记录。
    """

    def ratio_cell(ratio, counts, fps):
        return (
            f"<td>{ratio}<br>"
            f'<span class="muted">{counts}（{fps}）</span></td>'
        )

    def render_rows(rows, direct_note_by_seed, star_direct_off):
        out = []
        for seed, loss, rtt30, rtt60, d30, d60, checks30, checks60 in rows:
            star = "★" if (star_direct_off and seed == "7" and loss == "20%") else ""
            out.append(
                "<tr>"
                f"<td>{seed}</td>"
                f"<td>{loss}{star}</td>"
                f"<td>{direct_note_by_seed[seed]}</td>"
                f"<td>{rtt30}</td>"
                f"<td>{rtt60}</td>"
                + ratio_cell(*d30)
                + ratio_cell(*d60)
                + f"<td>{checks30} · {checks60}</td>"
                "</tr>"
            )
        return "".join(out)

    head = (
        "<thead><tr>"
        "<th>seed</th><th>设定丢包</th><th>直连路径</th>"
        "<th>活跃路径 RTT（30 fps 运行）</th><th>活跃路径 RTT（60 fps 运行）</th>"
        "<th>显示比例 30 fps</th><th>显示比例 60 fps</th>"
        "<th>检查通过（30 · 60 fps）</th>"
        "</tr></thead>"
    )
    # 活跃路径 RTT 是会话结束时实测的最小–最大（括注中位）。显示比例 =
    # 显示帧数 ÷ 编码帧数，括注显示帧数与全程显示帧率。
    off_rows = [
        ("7", "0%", "255–286（中位 270）", "254–287（中位 270）",
         ("98.0%", "679/693", "29.8 fps"), ("98.5%", "911/925", "39.9 fps"), "4/4", "4/4"),
        ("7", "20%", "254–287（中位 270）", "255–287（中位 271）",
         ("97.7%", "674/690", "29.7 fps"), ("98.0%", "799/815", "35.3 fps"), "5/5", "5/5"),
        ("7", "40%", "255–286（中位 270）", "244–279（中位 266）",
         ("79.2%", "541/683", "24.0 fps"), ("30.3%", "400/1319", "17.7 fps"), "4/5", "4/5"),
        ("42", "0%", "204–235（中位 227）", "203–235（中位 226）",
         ("98.1%", "679/692", "29.8 fps"), ("98.6%", "911/924", "40.0 fps"), "4/4", "4/4"),
        ("42", "20%", "208–241（中位 230）", "204–235（中位 227）",
         ("97.8%", "675/690", "29.6 fps"), ("98.2%", "757/771", "33.4 fps"), "5/5", "5/5"),
        ("42", "40%", "204–235（中位 226）", "204–235（中位 227）",
         ("80.9%", "556/687", "24.6 fps"), ("19.4%", "256/1321", "11.4 fps"), "5/5", "4/5"),
    ]
    # 对照组保留直连。直连候选本身只有 28 ms（seed 7）/ 32 ms（seed 42），
    # 低于 200 ms，会话结束时活跃，所以这几组的活跃 RTT 最小值低于带内。
    on_rows = [
        ("7", "0%", "29–254（中位 214）", "29–255（中位 214）",
         ("99.2%", "704/710", "29.5 fps"), ("99.0%", "937/946", "39.3 fps"), "4/4", "4/4"),
        ("7", "20%", "30–255（中位 214）", "29–255（中位 214）",
         ("99.0%", "700/707", "29.5 fps"), ("98.6%", "937/950", "40.2 fps"), "5/5", "5/5"),
        ("7", "40%", "29–255（中位 214）", "29–255（中位 214）",
         ("89.6%", "631/704", "27.3 fps"), ("66.5%", "908/1366", "40.2 fps"), "5/5", "4/5"),
        ("42", "0%", "34–233（中位 221）", "34–234（中位 222）",
         ("99.2%", "704/710", "29.5 fps"), ("99.2%", "937/945", "39.3 fps"), "4/4", "4/4"),
        ("42", "20%", "33–233（中位 222）", "34–233（中位 222）",
         ("98.7%", "695/704", "29.4 fps"), ("99.1%", "757/764", "31.6 fps"), "5/5", "5/5"),
        ("42", "40%", "36–234（中位 222）", "34–234（中位 222）",
         ("43.2%", "301/697", "13.3 fps"), ("42.4%", "573/1350", "24.4 fps"), "4/5", "4/5"),
    ]
    off_table = (
        f"<table>{head}<tbody>"
        + render_rows(off_rows, {"7": "关闭", "42": "关闭"}, star_direct_off=True)
        + "</tbody></table>"
    )
    on_table = (
        f"<table>{head}<tbody>"
        + render_rows(on_rows, {"7": "保留（直连候选 28 ms）", "42": "保留（直连候选 32 ms）"},
                      star_direct_off=False)
        + "</tbody></table>"
    )
    return f"""
<section class="scenario" id="rtt300" hidden>
  <h2>200–300 ms 延时专项测试</h2>
  <p>这一组回答的问题是：当实际在用的路径往返时延都在 200–300 ms 时，30 fps 和 60 fps 各能显示多少帧。做法是给测试工具加开关 <code>--relay_rtt_ms=200:300</code>，把 20 条中继候选的往返时延全部改到闭区间 [200, 300] ms 内（seed 7 实测 200–300 ms，seed 42 实测 202–296 ms），再跑关闭直连和保留直连的对照。会话 24 秒，VP9，仿真时间，丢包覆盖 0%、20%、40%，seed 7 和 seed 42 各跑一遍。丢包 0% 的组跑 4 项检查，其余组跑 5 项。</p>
  <p class="muted">这是测量，不是新的通过门槛：显示比例只记录，画质策略、纠错参数、选择器和验收门槛都没有改。显示比例 = 显示帧数 ÷ 编码帧数。</p>

  <h3>主表：关闭直连</h3>
  <p>直连路径被明确关闭，会话结束时活跃路径全部是中继，实测往返时延都在 200–300 ms 带内（这 12 组最小 203 ms，最大 287 ms）。</p>
  {off_table}
  <p class="muted">★ 行的 30 fps 那一组由协调方用同一开关复跑过，结果一致（见下）；主表其余各行和对照表都来自 T2 交付的单次运行输出。结束画质：0% 和 20% 丢包各组停在 1440p（60 fps、0% 丢包落在 1440p @ 40 fps 档）；40% 丢包各组落到 720p。</p>

  <h3>对照：保留直连</h3>
  <p>直连候选本身只有 28 ms（seed 7）/ 32 ms（seed 42），低于 200 ms，而且会话结束时处于活跃状态，所以这些组的活跃路径 RTT 最小值只有 29–36 ms。其余活跃中继路径仍在带内（seed 7 实测 201–255 ms，seed 42 实测 203–234 ms）。保留直连是为了看低时延直连会不会把结果带偏。</p>
  {on_table}

  <h3>协调方复跑（seed 7，30 fps，20% 丢包，关闭直连）</h3>
  <p>协调方用同一开关复跑了这一组，与主表 ★ 行一致：20 条中继候选 RTT 200–300 ms；会话结束时活跃路径 RTT 254–287 ms（中位 270，span 33 ms）；采集 712 帧、编码 690 帧、显示 674 帧（发送端丢弃 22 帧），显示比例 97.7%；结束画质 1440p @ 30 fps；checks: 5 of 5 passed。</p>

  <h3>怎么读这组数字</h3>
  <p>0% 和 20% 丢包：30 fps 测到 29.6–29.8 显示 fps（显示比例 97.7–98.1%），两个种子一致；60 fps 在 0% 丢包测到 39.9–40.0 显示 fps（98.5–98.6%，画质档落在 1440p @ 40），在 20% 丢包测到 33.4–35.3 显示 fps（98.0–98.2%，画质档落到 1440p @ 30）。</p>
  <p>40% 丢包是失败区：30 fps 掉到 24.0–24.6 显示 fps（79.2% / 80.9%，seed 7 一组低于现有 80% 显示线，display_follows_encode 检查失败）；60 fps 掉到 11.4–17.7 显示 fps（19.4–30.3%），两个种子的检查都没有过。保留直连的 40% 组里有三组同样低于 80% 线（66.5%、43.2%、42.4%），但 seed 7 的 30 fps 组是 89.6%——开/关直连哪个更好在种子间不一致，这是单种子单次的测量，不据此下结论。</p>
  <p class="muted">数字来源：T2 专项测试每次运行的 harness 原始输出（loss20.json / loss20.txt 摘要）逐格抄录，不做估算；★ 行另有协调方复跑记录。本组没有画时间曲线，因为专项测试的原始 JSON 不在报告站点的数据目录里。</p>
</section>
"""


def main():
    buttons = "".join(
        f'<button type="button" data-target="{sid}">{title}</button>'
        for sid, title in SCENARIOS
    )
    buttons += '<button type="button" data-target="fps">60 帧丢包阶梯</button>'
    buttons += '<button type="button" data-target="rtt300">200–300 ms 延时</button>'
    body = "".join(scenario_block(sid, title) for sid, title in SCENARIOS)
    body += fps_ladder()
    body += rtt_band_group()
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
    const hash = window.location.hash.replace("#", "");
    const fromHash = Array.prototype.some.call(sections, (section) => section.id === hash);
    show(fromHash ? hash : "loss20");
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
