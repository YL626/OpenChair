#!/usr/bin/env python3
"""S10.5 (#39): short host comparison of the multiprocess architecture (MP)
with the single-process threaded baseline (BL). SIMULATED, host-only; a
demonstration of the method, NOT the final evaluation campaign.

  baseline_compare.py --mp-exe ABS/openchair --bl-exe ABS/oc_baseline --out NEWDIR
                      [--steady-s 60] [--trials 3] [--trial-s 25] [--fault-at-s 10]

Method (tools/eval/BASELINE.md): both executables come from the same plain
build (same flags), run one at a time on the same idle host, alternating
MP/BL per trial, headless, SIMULATED input at the readers' default periods
(light 20 ms, distance 50 ms), heartbeat 1 s, periodic reports every 1 s,
the same restart policy (oc_recovery defaults). Only the light source is
faulted; distance is the unaffected source whose service is checked.

Experiments:
  steady          normal operation; total CPU/RSS/PSS of all processes,
                  sample latency and accounting
  crash_isolated  MP: SIGKILL the light reader (pidfd). BL: the light worker
                  takes a process-fatal fault (SIGKILL of the process); an
                  external restarter (this harness, standing in for systemd
                  or a supervisor) relaunches it after the policy backoff.
                  One fault per fresh run, so every trial is isolated.
  hang_isolated   MP: SIGSTOP the light reader. BL: the light worker stalls.
  exit_isolated   BL only: an ordinary, contained thread error (the worker
                  returns). The MP counterpart, a reader exiting on an error,
                  is detected by waitpid like a crash; it is not injected here.
  crash_repeated, hang_repeated: three light faults in one run, inside the
                  10-minute window (backoff 1, 2, 4 s).

Raw output stays in OUT/raw/ untouched; OUT/summary.{json,txt} are derived.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import platform
import random
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time

import mech_e
import ocinject
import oclog
import ocmon

H_NS = 10**9
BACKOFF_MS = (1000, 2000, 4000, 8000, 16000, 30000)       # oc_recovery defaults (level 1..)


def mono_ns() -> int:
    return time.clock_gettime_ns(time.CLOCK_MONOTONIC)


def sha256(path: str) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""):
            h.update(b)
    return h.hexdigest()


def kv(line: str) -> dict:
    return dict(re.findall(r"(\w+)=(\S+)", line))


def read_flog(path: str) -> list:
    try:
        with open(path, errors="replace") as f:
            return oclog.read_flog(f)[0]
    except FileNotFoundError:
        return []


def read_lines(path: str) -> list[str]:
    try:
        with open(path, errors="replace") as f:
            return f.readlines()
    except FileNotFoundError:
        return []


# ------------------------------------------------------------ memory sampler

class PssSampler(threading.Thread):
    """Every interval: Rss/Pss/Private of the root and its direct children from
    smaps_rollup (Pss divides shared pages among the processes sharing them, so
    a total over processes does not count the shared binary/libc text N times)."""

    def __init__(self, root: int, out_path: str, interval_s: float = 2.0):
        super().__init__(daemon=True)
        self.root, self.out_path, self.interval = root, out_path, interval_s
        self._halt = threading.Event()

    def stop(self):
        self._halt.set()

    @staticmethod
    def rollup(pid: int) -> dict | None:
        try:
            with open(f"/proc/{pid}/smaps_rollup") as f:
                d = {}
                for line in f:
                    k, _, v = line.partition(":")
                    if k in ("Rss", "Pss", "Private_Clean", "Private_Dirty"):
                        d[k] = int(v.split()[0])
                return d
        except (OSError, ValueError, IndexError):
            return None

    def run(self):
        with open(self.out_path, "a") as out:
            while not self._halt.is_set():
                t = mono_ns()
                procs = []
                for pid in [self.root] + ocmon.children_of(self.root):
                    r = self.rollup(pid)
                    if r is not None:
                        procs.append({"pid": pid, **r})
                if not procs:
                    break
                out.write(json.dumps({"mono_ns": t, "procs": procs}) + "\n")
                out.flush()
                self._halt.wait(self.interval)


# ------------------------------------------------------------- MP runs

def run_mp(exe: str, d: str, duration_s: float, faults: list[tuple[float, str, str]]) -> dict:
    """faults: (seconds after STARTUP_COMPLETE, comp, kind)."""
    os.makedirs(d)
    logdir = os.path.join(d, "log")
    os.makedirs(logdir)
    rt = tempfile.mkdtemp(prefix="ocb.", dir="/tmp")
    cmd = [exe, "--role", "supervisor", "--input", "sim", "--runtime-dir", rt, "--log-dir", logdir,
           "--child-stat-ms", "1000"]
    info = {"arch": "MP", "command": cmd, "faults": faults}
    out = open(os.path.join(d, "stdout.txt"), "w")
    err = open(os.path.join(d, "stderr.txt"), "w")
    sup = subprocess.Popen(cmd, stdout=out, stderr=err, stdin=subprocess.DEVNULL)
    mon = ocmon.Monitor(sup.pid, os.path.join(d, "monitor.jsonl"), 0.5)
    pss = PssSampler(sup.pid, os.path.join(d, "pss.jsonl"))
    mon.start()
    pss.start()
    flog = os.path.join(logdir, "fallback.log")
    try:
        end = time.monotonic() + 20
        t_start = None
        while time.monotonic() < end and t_start is None:
            for e in read_flog(flog):
                if e.ev == "STARTUP_COMPLETE":
                    t_start = e.mono_ns
            time.sleep(0.1)
        if t_start is None:
            raise RuntimeError("MP: no STARTUP_COMPLETE")
        info["startup_mono_ns"] = t_start
        with open(os.path.join(d, "injections.jsonl"), "a") as injf:
            for k, (at, comp, kind) in enumerate(faults, 1):
                while mono_ns() < t_start + int(at * H_NS):
                    time.sleep(0.01)
                ocinject.inject(sup.pid, comp, kind, f"f{k}", "SIMULATED", injf)
        while mono_ns() < t_start + int(duration_s * H_NS):
            time.sleep(0.05)
        info["stop_mono_ns"] = mono_ns()
        sup.send_signal(signal.SIGTERM)
        info["exit"] = sup.wait(30)
    finally:
        if sup.poll() is None:
            sup.kill()
            sup.wait()
        mon.stop()
        pss.stop()
        mon.join(5)
        pss.join(5)
        out.close()
        err.close()
        shutil.rmtree(rt, ignore_errors=True)
    with open(os.path.join(d, "run.json"), "w") as f:
        json.dump(info, f, indent=1)
    return info


# ------------------------------------------------------------- BL runs

def run_bl(exe: str, d: str, duration_s: float, faults: list[tuple[float, str, str]]) -> dict:
    """faults: (seconds after the first READY, comp, kind). A process that dies
    before the end is relaunched by this harness (the external restarter)
    after the policy backoff; consecutive restart levels 1, 2, 4 s."""
    os.makedirs(d)
    info = {"arch": "BL", "faults": faults, "incarnations": []}
    out = open(os.path.join(d, "stdout.txt"), "w")
    err = open(os.path.join(d, "stderr.txt"), "w")
    restarts = open(os.path.join(d, "restarter.jsonl"), "w")
    t_first = None
    level = 0
    k = 0
    try:
        while True:
            now = mono_ns()
            t0 = t_first if t_first is not None else now
            remaining = duration_s - (now - t0) / H_NS
            if remaining <= 0.5:
                break
            rel = (now - t0) / H_NS
            args = [exe, "--duration-ms", str(int(remaining * 1000)), "--stat-ms", "1000"]
            for at, comp, kind in faults:
                if at > rel:
                    args += ["--fault", f"{comp}:{kind}:{int((at - rel) * 1000)}"]
            p = subprocess.Popen(args, stdout=out, stderr=err, stdin=subprocess.DEVNULL)
            launch = mono_ns()
            if t_first is None:
                t_first = launch
            k += 1
            restarts.write(json.dumps({"type": "LAUNCH", "incarnation": k, "pid": p.pid, "mono_ns": launch,
                                       "args": args}) + "\n")
            restarts.flush()
            mon = ocmon.Monitor(p.pid, os.path.join(d, f"monitor-{k}.jsonl"), 0.5)
            pss = PssSampler(p.pid, os.path.join(d, "pss.jsonl"))
            mon.start()
            pss.start()
            rc = p.wait()                                   # blocks in waitpid: detection is immediate
            t_exit = mono_ns()
            mon.stop()
            pss.stop()
            mon.join(5)
            pss.join(5)
            restarts.write(json.dumps({"type": "EXIT", "incarnation": k, "pid": p.pid, "mono_ns": t_exit,
                                       "returncode": rc}) + "\n")
            restarts.flush()
            info["incarnations"].append({"pid": p.pid, "launch_mono_ns": launch, "exit_mono_ns": t_exit,
                                         "returncode": rc})
            if rc == 0 or rc == 3:
                break                                       # ran to the end (or a runtime error)
            delay = BACKOFF_MS[min(level, len(BACKOFF_MS) - 1)]
            level += 1
            restarts.write(json.dumps({"type": "BACKOFF", "mono_ns": mono_ns(), "delay_ms": delay}) + "\n")
            restarts.flush()
            time.sleep(delay / 1000)
    finally:
        out.close()
        err.close()
        restarts.close()
    info["first_launch_mono_ns"] = t_first
    info["exit"] = info["incarnations"][-1]["returncode"] if info["incarnations"] else None
    with open(os.path.join(d, "run.json"), "w") as f:
        json.dump(info, f, indent=1)
    return info


# ------------------------------------------------------------- analysis

def samplat_intervals(lines: list[str], src: str) -> list[dict]:
    """SAMPLAT intervals of one source as (session, first_rx_ns, last_rx_ns, n)."""
    out, sess = [], oclog.NO_SESSION
    for ln in lines:
        t = oclog.parse_tagged(ln)
        if t is None:
            continue
        tag, d = t
        if tag == "READY":
            sess = oclog.session_of(d, sess)
        if tag == "SAMPLAT" and d.get("src") == src:
            out.append({"session": sess, "first": int(d["first_rx_us"]) * 1000, "last": int(d["last_rx_us"]) * 1000,
                        "n": int(d["n"]), "hub_inst": d.get("hub_inst")})
    return sorted(out, key=lambda x: x["first"])


def service_gap_ms(ivs: list[dict], t0: int, span_ns: int = 10 * H_NS) -> dict:
    """Largest gap in delivered samples (between consecutive reported intervals)
    around t0, and whether the delivering hub changed. Interval resolution: a
    gap inside one interval is not visible (bounded by the 50 ms period when the
    interval holds the expected count)."""
    near = [iv for iv in ivs if iv["last"] >= t0 - H_NS and iv["first"] <= t0 + span_ns]
    gaps = [(b["first"] - a["last"]) / 1e6 for a, b in zip(near, near[1:])]
    return {"max_gap_ms": round(max(gaps), 1) if gaps else None, "intervals": len(near),
            "hub_changed": len({(iv["session"], iv["hub_inst"]) for iv in near}) > 1}


def analyze_mp(d: str, info: dict) -> dict:
    lines = read_lines(os.path.join(d, "stdout.txt"))
    events = read_flog(os.path.join(d, "log", "fallback.log"))
    injs = [json.loads(x) for x in read_lines(os.path.join(d, "injections.jsonl")) if x.strip()]
    dist = samplat_intervals(lines, "distance")
    trials = []
    for rec in injs:
        t = mech_e.analyze_trial(rec, events, None)
        g = service_gap_ms(dist, rec["mono_ns"])
        dist_restart = any(e.ev in ("CHILD_EXIT", "SPAWN") and e.comp in ("distance", "hub") and e.mono_ns
                           and rec["mono_ns"] <= e.mono_ns <= rec["mono_ns"] + 10 * H_NS for e in events)
        trials.append({"arch": "MP", "id": rec["id"], "kind": rec["kind"], "status": t.get("status"),
                       "isolation": mech_e.isolation(t), "fails_in_window": t.get("fails_in_window"),
                       "detect_ms": t.get("detect_ms"), "valid_ms": t.get("valid_ms"),
                       "backoff_ms": t.get("policy_backoff_ms"), "unaffected_source_interrupted": dist_restart,
                       "unaffected_max_gap_ms": g["max_gap_ms"], "hub_survived": not g["hub_changed"],
                       "via": rec.get("via")})
    return {"trials": trials, "lines": lines}


def bev(lines: list[str]) -> list[dict]:
    out, sess = [], oclog.NO_SESSION
    for ln in lines:
        if ln.startswith("READY "):
            sess = kv(ln).get("session", sess)
        elif ln.startswith("BEV "):
            out.append({**kv(ln), "session": sess})
    return out


def analyze_bl(d: str, info: dict) -> dict:
    lines = read_lines(os.path.join(d, "stdout.txt"))
    ev = bev(lines)
    rs = [json.loads(x) for x in read_lines(os.path.join(d, "restarter.jsonl")) if x.strip()]
    dist = samplat_intervals(lines, "distance")
    trials = []
    process_fails = 0
    for f in [e for e in ev if e["ev"] == "FAULT"]:
        t0, kind, inst, sess = int(f["t_ns"]), f["kind"], f["inst"], f["session"]
        row = {"arch": "BL", "kind": kind, "fault_t_ns": t0}
        if kind == "crash":                                   # process-fatal: the restarter's view
            process_fails += 1
            ex = next((r for r in rs if r["type"] == "EXIT" and r["mono_ns"] >= t0), None)
            bo = next((r for r in rs if r["type"] == "BACKOFF" and r["mono_ns"] >= t0), None)
            nxt_sess = next((e["session"] for e in ev if e["session"] != sess and e["ev"] == "SPAWN"
                             and int(e["t_ns"]) > t0), None)
            valid = next((int(e["t_ns"]) for e in ev if e["session"] == nxt_sess and e["ev"] == "SOURCE_VALID"
                          and e["src"] == "light"), None)
            dvalid = next((int(e["t_ns"]) for e in ev if e["session"] == nxt_sess and e["ev"] == "FIRST_SAMPLE"
                           and e["src"] == "distance"), None)
            last_d = max((iv["last"] for iv in dist if iv["session"] == sess and iv["last"] <= t0), default=None)
            row.update({"detect_ms": None if ex is None else (ex["mono_ns"] - t0) / 1e6,
                        "detected_by": "external restarter (waitpid)",
                        "valid_ms": None if valid is None else (valid - t0) / 1e6,
                        "backoff_ms": None if bo is None else bo["delay_ms"],
                        "status": "RECOVERED" if valid else "NOT_RECOVERED",
                        "fails_in_window": process_fails,
                        "unaffected_source_interrupted": True, "hub_survived": False,
                        "unaffected_outage_ms": None if dvalid is None else (dvalid - t0) / 1e6,
                        "unaffected_max_gap_ms_lower_bound": None if (dvalid is None or last_d is None)
                        else round((dvalid - last_d) / 1e6, 1),
                        "state_lost": "every thread, hub state, session (new session id)"})
        else:                                                 # contained: the in-process watchdog
            det = next((e for e in ev if e["session"] == sess and e["ev"] == "DETECT" and e["src"] == "light"
                        and e["inst"] == inst), None)
            rec = next((e for e in ev if e["session"] == sess and e["ev"] == "REC" and e["src"] == "light"
                        and e.get("counted") == "1" and det is not None and e["t_ns"] == det["t_ns"]), None)
            spawn = next((e for e in ev if e["session"] == sess and e["ev"] == "SPAWN" and e["src"] == "light"
                          and int(e["t_ns"]) > t0), None)
            valid = None if spawn is None else next(
                (int(e["t_ns"]) for e in ev if e["session"] == sess and e["ev"] == "SOURCE_VALID"
                 and e["src"] == "light" and e["inst"] == spawn["inst"]), None)
            g = service_gap_ms(dist, t0)
            dist_restart = any(e["session"] == sess and e["ev"] in ("SPAWN", "DETECT") and e["src"] == "distance"
                               and t0 <= int(e["t_ns"]) <= t0 + 10 * H_NS for e in ev)
            bo_rec = next((e for e in ev if e["session"] == sess and e["ev"] == "REC" and e["src"] == "light"
                           and e.get("to") == "BACKOFF" and det is not None
                           and int(e["t_ns"]) >= int(det["t_ns"])), None)
            row.update({"detect_ms": None if det is None else (int(det["t_ns"]) - t0) / 1e6,
                        "detected_by": "in-process watchdog (oc_recovery)",
                        "valid_ms": None if valid is None else (valid - t0) / 1e6,
                        "backoff_ms": None if bo_rec is None else int(bo_rec["delay_ms"]),
                        "status": "RECOVERED" if valid else ("NOT_DETECTED" if det is None else "NOT_RECOVERED"),
                        "fails_in_window": None if rec is None else int(rec["fails"]),
                        "unaffected_source_interrupted": dist_restart, "unaffected_max_gap_ms": g["max_gap_ms"],
                        "hub_survived": not g["hub_changed"],
                        "abandoned_thread": kind == "hang"})
        row["isolation"] = ("isolated" if row.get("fails_in_window") == 1 else
                            "repeated" if (row.get("fails_in_window") or 0) > 1 else "unclassified")
        trials.append(row)
    return {"trials": trials, "lines": lines}


def resources(d: str, steady_from_ns: int, steady_to_ns: int) -> dict:
    """Total footprint of every process of the architecture over the steady window."""
    recs = []
    for name in sorted(os.listdir(d)):
        if name.startswith("monitor"):
            recs += [r for r in (json.loads(x) for x in read_lines(os.path.join(d, name)) if x.strip())
                     if r.get("type") == "proc"]
    recs = [r for r in recs if steady_from_ns <= r["mono_ns"] <= steady_to_ns]
    by_round: dict[int, list] = {}
    for r in recs:
        by_round.setdefault(r["mono_ns"], []).append(r)
    rss_tot = [sum(r["rss_kib"] for r in v) for v in by_round.values()]
    thr_tot = [sum(r["threads"] for r in v) for v in by_round.values()]
    fds_tot = [sum(r["fds"] or 0 for r in v) for v in by_round.values()]
    nproc = [len(v) for v in by_round.values()]
    cpu = 0.0
    per_proc = {}
    by_pid: dict[tuple, list] = {}
    for r in recs:
        by_pid.setdefault((r["pid"], r["starttime"]), []).append(r)
    span = (steady_to_ns - steady_from_ns) / H_NS
    for (pid, _st), v in by_pid.items():
        v.sort(key=lambda r: r["mono_ns"])
        ticks = (v[-1]["utime"] + v[-1]["stime"]) - (v[0]["utime"] + v[0]["stime"])
        el = (v[-1]["mono_ns"] - v[0]["mono_ns"]) / H_NS
        if el > 0:
            pct = 100.0 * ticks / ocmon.CLK_TCK / el
            per_proc[f"{v[0]['role']}:{pid}"] = {"cpu_pct": round(pct, 3), "rss_kib_max": max(r["rss_kib"] for r in v),
                                                "threads": max(r["threads"] for r in v),
                                                "fds_max": max(r["fds"] or 0 for r in v)}
            cpu += ticks / ocmon.CLK_TCK
    pss = [json.loads(x) for x in read_lines(os.path.join(d, "pss.jsonl")) if x.strip()]
    pss = [p for p in pss if steady_from_ns <= p["mono_ns"] <= steady_to_ns]
    tot = lambda p, k: sum(q.get(k, 0) for q in p["procs"])            # noqa: E731
    return {"window_s": round(span, 1), "rounds": len(by_round),
            "processes": max(nproc) if nproc else 0,
            "cpu_pct_total": round(100.0 * cpu / span, 3) if span > 0 else None,
            "cpu_tick_resolution_pct": round(100.0 / ocmon.CLK_TCK / span, 3) if span > 0 else None,
            # each process's tick difference is uncertain by up to one tick, so the
            # summed figure is uncertain by up to one tick per process (review F1)
            "cpu_total_uncertainty_pct": (round(len(per_proc) * 100.0 / ocmon.CLK_TCK / span, 3)
                                          if span > 0 else None),
            "rss_kib_total_max": max(rss_tot) if rss_tot else None,
            "pss_kib_total_max": max((tot(p, "Pss") for p in pss), default=None),
            "private_kib_total_max": max((tot(p, "Private_Clean") + tot(p, "Private_Dirty") for p in pss),
                                         default=None),
            "threads_total_max": max(thr_tot) if thr_tot else None,
            "fds_total_max": max(fds_tot) if fds_tot else None, "per_process": per_proc}


def steady_window(arch: str, d: str, info: dict, lines: list[str]) -> tuple[int, int]:
    if arch == "MP":
        return info["startup_mono_ns"] + 5 * H_NS, info["stop_mono_ns"] - H_NS
    ready = next(int(kv(x)["t_ns"]) for x in lines if x.startswith("READY "))
    stop = next((int(kv(x)["t_ns"]) for x in lines if x.startswith("BEV ev=STOPPING")), None)
    return ready + 5 * H_NS, (stop or info["incarnations"][-1]["exit_mono_ns"]) - H_NS


# ------------------------------------------------------------- driver

def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--mp-exe", required=True)
    ap.add_argument("--bl-exe", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--steady-s", type=float, default=60.0)
    ap.add_argument("--trials", type=int, default=3)
    ap.add_argument("--trial-s", type=float, default=25.0)
    ap.add_argument("--fault-at-s", type=float, default=10.0)
    ap.add_argument("--seed", type=int, default=370,
                    help="fault-time jitter: each fault gets a uniform 0..1 s offset (same for MP and BL of a "
                         "trial), so faults fall at a random phase of the 1 s heartbeat in both architectures")
    a = ap.parse_args(argv)
    out = os.path.abspath(a.out)
    raw = os.path.join(out, "raw")
    os.makedirs(raw, exist_ok=False)
    meta = {"tool": "baseline_compare", "evidence_class": "HOST-GENERATED, SIMULATED", "host": platform.node(),
            "kernel": platform.release(), "machine": platform.machine(), "python": platform.python_version(),
            "cpus": os.cpu_count(), "clk_tck": ocmon.CLK_TCK, "args": vars(a),
            "mp_exe": a.mp_exe, "mp_sha256": sha256(a.mp_exe), "bl_exe": a.bl_exe, "bl_sha256": sha256(a.bl_exe),
            "pidfd": ocinject.PidfdOps().available(), "start_wall": time.time()}
    try:
        meta["git_head"] = subprocess.run(["git", "rev-parse", "HEAD"], capture_output=True, text=True,
                                          check=True).stdout.strip()
    except (OSError, subprocess.CalledProcessError):
        meta["git_head"] = "unknown"
    plan = [("steady", "MP", a.steady_s, []), ("steady", "BL", a.steady_s, [])]
    fa = a.fault_at_s
    rng = random.Random(a.seed)
    j = lambda: round(rng.uniform(0.0, 1.0), 3)                    # noqa: E731
    for k in range(1, a.trials + 1):
        jc, jh, je = j(), j(), j()
        plan += [(f"crash_isolated/t{k}", "MP", a.trial_s, [(fa + jc, "light", "crash")]),
                 (f"crash_isolated/t{k}", "BL", a.trial_s, [(fa + jc, "light", "crash")]),
                 (f"hang_isolated/t{k}", "MP", a.trial_s, [(fa + jh, "light", "hang")]),
                 (f"hang_isolated/t{k}", "BL", a.trial_s, [(fa + jh, "light", "hang")]),
                 (f"exit_isolated/t{k}", "BL", a.trial_s, [(fa + je, "light", "exit")])]
    rep_crash = [(fa + j(), "light", "crash"), (fa + 6 + j(), "light", "crash"), (fa + 14 + j(), "light", "crash")]
    rep_hang = [(fa + j(), "light", "hang"), (fa + 9 + j(), "light", "hang"), (fa + 20 + j(), "light", "hang")]
    plan += [("crash_repeated", "MP", fa + 26, rep_crash), ("crash_repeated", "BL", fa + 26, rep_crash),
             ("hang_repeated", "MP", fa + 36, rep_hang), ("hang_repeated", "BL", fa + 36, rep_hang)]
    meta["plan"] = [(e, arch, dur, f) for e, arch, dur, f in plan]
    results = {"steady": {}, "trials": [], "runs": []}
    for exp, arch, dur, faults in plan:
        d = os.path.join(raw, exp, arch)
        print(f"[{time.strftime('%H:%M:%S')}] {exp} {arch} ({dur:.0f} s)", flush=True)
        info = run_mp(a.mp_exe, d, dur, faults) if arch == "MP" else run_bl(a.bl_exe, d, dur, faults)
        an = analyze_mp(d, info) if arch == "MP" else analyze_bl(d, info)
        lines = an.pop("lines")
        for t in an["trials"]:
            t["experiment"] = exp.split("/")[0]
            t["run"] = exp
        results["trials"] += an["trials"]
        lo, hi = steady_window(arch, d, info, lines)
        run_res = {"experiment": exp, "arch": arch, "exit": info.get("exit"),
                   "incarnations": len(info.get("incarnations", [])) or 1,
                   "stderr_bytes": os.path.getsize(os.path.join(d, "stderr.txt")),
                   "accounting": mech_e.loss_accounting(lines)["totals"]}
        if exp == "steady":
            lat = mech_e.latency_report(lines)
            results["steady"][arch] = {"resources": resources(d, lo, hi), "latency": lat["all"],
                                       "latency_collection": lat["collection"],
                                       "accounting": mech_e.loss_accounting(lines)}
        results["runs"].append(run_res)
    meta["end_wall"] = time.time()
    summary = {"meta": meta, **results}
    with open(os.path.join(out, "summary.json"), "w") as f:
        json.dump(summary, f, indent=1, default=str)
    text = render(summary)
    with open(os.path.join(out, "summary.txt"), "w") as f:
        f.write(text)
    print(text)
    return 0


def stats(vals: list) -> str:
    v = sorted(x for x in vals if x is not None)
    if not v:
        return "n=0"
    return f"n={len(v)} min={v[0]:.1f} med={v[len(v) // 2]:.1f} max={v[-1]:.1f}"


def render(s: dict) -> str:
    L = ["S10.5 Mechanism E comparison: multiprocess (MP) vs single-process threaded baseline (BL)",
         "HOST-GENERATED, SIMULATED. A short demonstration, not the final campaign; never Pi evidence.", ""]
    L.append("Steady state (total over all processes of each architecture):")
    for arch in ("MP", "BL"):
        st = s["steady"].get(arch)
        if not st:
            continue
        r = st["resources"]
        L.append(f"  {arch}: processes={r['processes']} threads={r['threads_total_max']} cpu={r['cpu_pct_total']}% "
                 f"+/- {r.get('cpu_total_uncertainty_pct')}% ({r['processes']} processes x 1 tick) rss_sum={r['rss_kib_total_max']} KiB "
                 f"pss_sum={r['pss_kib_total_max']} KiB private={r['private_kib_total_max']} KiB "
                 f"fds={r['fds_total_max']} window={r['window_s']} s")
        for src in ("light", "distance"):
            la = st["latency"].get(src, {})
            L.append(f"      latency {src}: n={la.get('n')} p50={la.get('p50_us')} p95={la.get('p95_us')} "
                     f"p99={la.get('p99_us')} max={la.get('max_us')} us")
        L.append(f"      accounting: {st['accounting']['totals']}")
    L.append("")
    L.append("Faults on the light source (ms after the fault; isolated and repeated kept apart):")
    groups: dict[tuple, list] = {}
    for t in s["trials"]:
        groups.setdefault((t["experiment"], t["arch"], t["kind"], t["isolation"]), []).append(t)
    for (exp, arch, kind, iso), ts in sorted(groups.items()):
        st = {}
        for t in ts:
            st[t["status"]] = st.get(t["status"], 0) + 1
        L.append(f"  {exp:15s} {arch} {kind:5s} {iso:12s} trials={len(ts)} status={st}")
        L.append(f"      detect   {stats([t.get('detect_ms') for t in ts])}")
        L.append(f"      valid    {stats([t.get('valid_ms') for t in ts])}  (includes backoff "
                 f"{sorted({t.get('backoff_ms') for t in ts}, key=str)} ms)")
        if arch == "BL" and kind == "crash":
            L.append(f"      unaffected distance: interrupted in every trial; outage "
                     f"{stats([t.get('unaffected_outage_ms') for t in ts])}; hub and all state lost")
        else:
            L.append(f"      unaffected distance: interrupted={sum(bool(t.get('unaffected_source_interrupted')) for t in ts)}"
                     f"/{len(ts)}; max gap {stats([t.get('unaffected_max_gap_ms') for t in ts])}; "
                     f"hub survived {sum(bool(t.get('hub_survived')) for t in ts)}/{len(ts)}")
    L.append("")
    L.append("Runs: " + "; ".join(f"{r['experiment']} {r['arch']} exit={r['exit']} incarnations={r['incarnations']} "
                                  f"stderr={r['stderr_bytes']}B" for r in s["runs"]))
    return "\n".join(L) + "\n"


if __name__ == "__main__":
    sys.exit(main())
