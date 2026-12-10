#!/usr/bin/env python3
"""Soak resource extraction and SVG plots (stdlib only).

Reads raw/monitor.jsonl, raw/injections.jsonl, raw/runner.jsonl and
app-log/fallback.log of a soak run directory (read-only) and writes
resources.json, cpu.svg, rss.svg into OUT.

CPU% per process instance = delta(utime+stime)/clk_tck / delta(mono) over
consecutive /proc samples (10 s), aggregated into BIN_S bins (mean) for
plotting. Each replacement instance is a separate series.
usage: soak_plots.py RUN_DIR OUT_DIR
"""
import json, sys, os, statistics as st

RUN, OUT = sys.argv[1], sys.argv[2]
BIN_S = 600.0
os.makedirs(OUT, exist_ok=True)

hdr = None
procs = {}  # (pid, starttime) -> dict
with open(os.path.join(RUN, "raw/monitor.jsonl")) as f:
    for line in f:
        r = json.loads(line)
        if r.get("type") == "header":
            hdr = hdr or r
            continue
        if r.get("type") != "proc":
            continue
        k = (r["pid"], r["starttime"])
        p = procs.setdefault(k, {"role": r["role"], "inst": r["inst"], "pid": r["pid"], "s": []})
        p["s"].append((r["mono_ns"] / 1e9, r["utime"] + r["stime"], r["rss_kib"], r["fds"], r["threads"]))
tck = hdr["clk_tck"]

flog_start = None
with open(os.path.join(RUN, "app-log/fallback.log")) as f:
    for line in f:
        if " ev=STARTUP_COMPLETE " in line:
            flog_start = float(line.split(" mono=")[1].split()[0])
            break
t0 = flog_start

inj = []
with open(os.path.join(RUN, "raw/injections.jsonl")) as f:
    for line in f:
        r = json.loads(line)
        if r.get("type") == "injection":
            inj.append((r["id"], r["comp"], r["kind"], r["signal"], (r["mono_ns"] / 1e9 - t0) / 3600))

disk = []
with open(os.path.join(RUN, "raw/runner.jsonl")) as f:
    for line in f:
        r = json.loads(line)
        if r.get("type") in ("DISK", "DISK_FINAL"):
            disk.append(((r["mono_ns"] / 1e9 - t0) / 3600, r["used"]))

out = {"t0_mono_s": t0, "bin_s": BIN_S, "processes": [], "injections": inj}
series = []
for (pid, stt), p in sorted(procs.items(), key=lambda kv: kv[1]["s"][0][0]):
    s = p["s"]
    cpu = []  # (t_h, pct) per interval
    for a, b in zip(s, s[1:]):
        dt = b[0] - a[0]
        if dt > 0:
            cpu.append(((b[0] - t0) / 3600, 100.0 * (b[1] - a[1]) / tck / dt))
    tot = 100.0 * (s[-1][1] - s[0][1]) / tck / (s[-1][0] - s[0][0])
    bins = {}
    for t, c in cpu:
        bins.setdefault(int(t * 3600 // BIN_S), []).append(c)
    bcpu = sorted((k * BIN_S / 3600 + BIN_S / 7200, st.mean(v)) for k, v in bins.items())
    rss = [x[2] for x in s]
    span_h = (s[-1][0] - s[0][0]) / 3600
    label = f"{p['role']} inst={p['inst'] if p['inst'] is not None else '-'} pid={pid}"
    out["processes"].append({
        "label": label, "role": p["role"], "inst": p["inst"], "pid": pid, "starttime": stt,
        "samples": len(s), "first_h": round((s[0][0] - t0) / 3600, 4), "last_h": round((s[-1][0] - t0) / 3600, 4),
        "span_h": round(span_h, 3),
        "cpu_pct_mean_whole_life": round(tot, 4),
        "cpu_pct_10min_bins": {"min": round(min(c for _, c in bcpu), 4), "p50": round(st.median(c for _, c in bcpu), 4),
                                 "max": round(max(c for _, c in bcpu), 4)},
        "cpu_pct_10s_max": round(max(c for _, c in cpu), 3),
        "rss_kib": {"first": rss[0], "last": rss[-1], "min": min(rss), "max": max(rss),
                    "growth_kib_per_24h": round((rss[-1] - rss[0]) / span_h * 24, 3) if span_h else None},
        "fds": {"min": min(x[3] for x in s), "max": max(x[3] for x in s)},
        "threads": {"min": min(x[4] for x in s), "max": max(x[4] for x in s)},
    })
    rb = {}
    for x in s:
        k = int((x[0] - t0) // BIN_S)
        rb[k] = max(rb.get(k, 0), x[2])
    brss = sorted((k * BIN_S / 3600 + BIN_S / 7200, v) for k, v in rb.items())
    series.append((label, p["role"], bcpu, brss))
out["disk"] = {"first": disk[0], "last": disk[-1],
               "growth_bytes_per_h": round((disk[-1][1] - disk[0][1]) / (disk[-1][0] - disk[0][0]), 1)}
json.dump(out, open(os.path.join(OUT, "resources.json"), "w"), indent=1)

# ---------------- SVG ----------------
ROLE_COL = {"supervisor": "#4a4a4a", "hub": "#1f6fb2", "light": "#d4860b", "distance": "#2a9d5c"}
DASH = ["", "6 3", "2 3"]  # successive instances of one role


def svg_plot(fname, title, ylab, data, ymax, yfmt, ymin=0.0):
    W, H, L, R, T, B = 960, 420, 70, 260, 50, 50
    pw, ph = W - L - R, H - T - B
    xmax = 49.0
    X = lambda h: L + pw * max(0.0, min(h, xmax)) / xmax
    Y = lambda v: T + ph * (1 - (v - ymin) / (ymax - ymin))
    o = [f'<svg xmlns="http://www.w3.org/2000/svg" width="{W}" height="{H}" viewBox="0 0 {W} {H}" '
         'font-family="Helvetica,Arial,sans-serif" font-size="12">',
         f'<rect width="{W}" height="{H}" fill="#ffffff"/>',
         f'<text x="{L}" y="22" font-size="15" font-weight="bold">{title}</text>',
         f'<text x="{L}" y="38" fill="#555">Graded LIVE soak g1, run 4a7bd367, build dbec8f5. x = hours since STARTUP_COMPLETE</text>']
    for i in range(0, 6):
        v = ymin + (ymax - ymin) * i / 5
        o.append(f'<line x1="{L}" x2="{L+pw}" y1="{Y(v):.1f}" y2="{Y(v):.1f}" stroke="#e5e5e5"/>')
        o.append(f'<text x="{L-6}" y="{Y(v)+4:.1f}" text-anchor="end">{yfmt(v)}</text>')
    for h in range(0, 49, 6):
        o.append(f'<line x1="{X(h):.1f}" x2="{X(h):.1f}" y1="{T}" y2="{T+ph}" stroke="#f0f0f0"/>')
        o.append(f'<text x="{X(h):.1f}" y="{T+ph+16}" text-anchor="middle">{h}</text>')
    o.append(f'<text x="{L+pw/2}" y="{H-8}" text-anchor="middle">hours</text>')
    o.append(f'<text x="16" y="{T+ph/2}" transform="rotate(-90 16 {T+ph/2})" text-anchor="middle">{ylab}</text>')
    o.append(f'<rect x="{L}" y="{T}" width="{pw}" height="{ph}" fill="none" stroke="#999"/>')
    for fid, comp, kind, sig, h in inj:
        o.append(f'<line x1="{X(h):.1f}" x2="{X(h):.1f}" y1="{T}" y2="{T+ph}" stroke="#c0392b" stroke-dasharray="4 3"/>')
        o.append(f'<text x="{X(h)+3:.1f}" y="{T+12}" fill="#c0392b" font-size="11">{fid} {comp} {kind} ({sig})</text>')
    seen = {}
    ly = T + 4
    for label, role, pts in data:
        k = seen.get(role, 0); seen[role] = k + 1
        d = " ".join(f"{'M' if i == 0 else 'L'}{X(t):.1f},{Y(max(ymin, min(v, ymax))):.1f}" for i, (t, v) in enumerate(pts))
        dash = f' stroke-dasharray="{DASH[k % 3]}"' if DASH[k % 3] else ""
        o.append(f'<path d="{d}" fill="none" stroke="{ROLE_COL[role]}" stroke-width="1.8"{dash}/>')
        ly += 18
        o.append(f'<line x1="{L+pw+12}" x2="{L+pw+40}" y1="{ly-4}" y2="{ly-4}" stroke="{ROLE_COL[role]}" stroke-width="2.2"{dash}/>')
        o.append(f'<text x="{L+pw+46}" y="{ly}">{label}</text>')
    ly += 26
    o.append(f'<line x1="{L+pw+12}" x2="{L+pw+40}" y1="{ly-4}" y2="{ly-4}" stroke="#c0392b" stroke-dasharray="4 3"/>')
    o.append(f'<text x="{L+pw+46}" y="{ly}">injected fault</text>')
    o.append("</svg>")
    open(os.path.join(OUT, fname), "w").write("\n".join(o))


svg_plot("cpu.svg", "CPU utilization per process instance (10-minute means of 10 s /proc samples)",
         "CPU % of one core", [(l, r, c) for l, r, c, _ in series], 1.5, lambda v: f"{v:.1f}")
svg_plot("rss.svg", "Resident set size (RSS) per process instance (10-minute maxima of 10 s /proc samples)",
         "RSS (KiB), axis 1650-1900", [(l, r, s) for l, r, _, s in series], 1900, lambda v: f"{v:.0f}", 1650)
print(json.dumps({k: v for k, v in out.items() if k != "processes"}, indent=1))
for p in out["processes"]:
    print(json.dumps(p))
