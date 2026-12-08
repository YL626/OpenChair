#!/usr/bin/env python3
"""Small host demonstration of the Mechanism E measurement tools (S10.3, #39).

NOT the evaluation campaign: a few injections to show the tools work end to
end on SIMULATED input. It starts the supervisor (--simulate), the /proc
monitor, an idle latency window, an optional loaded window (busy-loop
processes), then serialized faults: each injection waits until the analyzer
sees the replacement deliver a valid sample (or a timeout) before the next.
Raw artifacts go to OUT/raw/ untouched; OUT/summary.{json,txt} are derived.

Keep the per-child fault count below the restart budget (5 failures in 10
minutes), or the child is deliberately left down (RESTART_EXHAUSTED).

Usage: mech_e_demo.py --exe build/plain/openchair --out DIR
         [--crashes-per-reader 3] [--hangs-per-reader 1] [--hub-crashes 1]
         [--idle-s 10] [--load-s 0 --load-procs N] [--child-stat-ms 1000]
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import platform
import shutil
import signal
import subprocess
import sys
import tempfile
import time

import mech_e
import ocinject
import oclog
import ocmon


def read_events(path: str):
    try:
        with open(path, errors="replace") as f:
            return oclog.read_flog(f)[0]
    except FileNotFoundError:
        return []


def wait_for(path: str, pred, timeout_s: float, proc=None) -> bool:
    end = time.monotonic() + timeout_s
    while time.monotonic() < end:
        if pred(read_events(path)):
            return True
        if proc is not None and proc.poll() is not None:
            return False                         # the supervisor is gone: stop waiting
        time.sleep(0.2)
    return False


def sha256(path: str) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""):
            h.update(b)
    return h.hexdigest()


def git_head() -> str:
    try:
        return subprocess.run(["git", "rev-parse", "HEAD"], capture_output=True, text=True, check=True).stdout.strip()
    except (OSError, subprocess.CalledProcessError):
        return "unknown"


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--exe", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--crashes-per-reader", type=int, default=3)
    ap.add_argument("--hangs-per-reader", type=int, default=1)
    ap.add_argument("--hub-crashes", type=int, default=1)
    ap.add_argument("--idle-s", type=float, default=10.0)
    ap.add_argument("--load-s", type=float, default=0.0)
    ap.add_argument("--load-procs", type=int, default=0)
    ap.add_argument("--child-stat-ms", type=int, default=1000)
    ap.add_argument("--settle-s", type=float, default=2.0)
    ap.add_argument("--recover-timeout-s", type=float, default=30.0)
    a = ap.parse_args(argv)
    if a.crashes_per_reader + a.hangs_per_reader > 4 or a.hub_crashes > 4:
        ap.error("more than 4 faults per child would exhaust the restart budget (5 in 10 min)")
    if a.child_stat_ms < 100:
        # C2: evaluation needs periodic reports; 0 would leave a killed hub's whole
        # latency interval unreported, and 1..99 is refused by the supervisor
        ap.error("--child-stat-ms must be 100..60000 for evaluation runs")

    exe = os.path.abspath(a.exe)
    a.out = os.path.abspath(a.out)               # the supervisor requires absolute directories
    raw = os.path.join(a.out, "raw")
    logdir = os.path.join(raw, "log")
    os.makedirs(logdir, exist_ok=False)
    flog = os.path.join(logdir, "fallback.log")
    rt = tempfile.mkdtemp(prefix="oc.", dir="/tmp")          # AF_UNIX paths must be short
    cmd = [exe, "--role", "supervisor", "--simulate", "--runtime-dir", rt, "--log-dir", logdir,
           "--child-stat-ms", str(a.child_stat_ms)]
    run = {"tool": "mech_e_demo", "origin": "SIMULATED", "host": platform.node(), "kernel": platform.release(),
           "python": platform.python_version(), "git_head": git_head(), "exe": exe, "exe_sha256": sha256(exe),
           "command": cmd, "args": vars(a), "windows": {}, "sequence": [], "note":
           "host-generated SIMULATED demonstration; not Raspberry Pi evidence"}
    out = open(os.path.join(raw, "supervisor.stdout"), "w")
    err = open(os.path.join(raw, "supervisor.stderr"), "w")
    sup = subprocess.Popen(cmd, stdout=out, stderr=err, stdin=subprocess.DEVNULL)
    mon = ocmon.Monitor(sup.pid, os.path.join(raw, "monitor.jsonl"), 0.5)
    mon.start()
    load = []
    rc = 1
    try:
        if not wait_for(flog, lambda ev: any(e.ev == "STARTUP_COMPLETE" for e in ev), 20, sup):
            print(f"demo: no STARTUP_COMPLETE (supervisor exit={sup.poll()})", file=sys.stderr)
            return 1
        t0 = ocmon.mono_ns() // 1000
        time.sleep(a.idle_s)
        run["windows"]["idle"] = [t0, ocmon.mono_ns() // 1000]
        if a.load_s > 0 and a.load_procs > 0:
            load = [subprocess.Popen([sys.executable, "-c", "while True: pass"]) for _ in range(a.load_procs)]
            time.sleep(1.0)                                   # let the load start
            t0 = ocmon.mono_ns() // 1000
            time.sleep(a.load_s)
            run["windows"]["loaded"] = [t0, ocmon.mono_ns() // 1000]
            for p in load:
                p.kill()
            for p in load:
                p.wait()
            load = []
        seq = []
        for _ in range(a.crashes_per_reader):
            seq += [("light", "crash"), ("distance", "crash")]
        for _ in range(a.hangs_per_reader):
            seq += [("light", "hang"), ("distance", "hang")]
        seq += [("hub", "crash")] * a.hub_crashes
        with open(os.path.join(raw, "injections.jsonl"), "a") as injf:
            for k, (role, kind) in enumerate(seq, 1):
                rec = ocinject.inject(sup.pid, role, kind, f"inj-{k:03d}", "SIMULATED", injf)
                ok = rec.get("ok") and wait_for(
                    flog, lambda ev, r=rec: mech_e.analyze_trial(r, ev, None)["status"] == "RECOVERED",
                    a.recover_timeout_s, sup)
                run["sequence"].append({"id": rec["id"], "role": role, "kind": kind, "injected": rec.get("ok"),
                                        "recovered_within_timeout": bool(ok)})
                time.sleep(a.settle_s)
        sup.send_signal(signal.SIGTERM)
        try:
            rc = sup.wait(30)
        except subprocess.TimeoutExpired:
            sup.kill()
            rc = sup.wait()
            run["supervisor_killed_after_timeout"] = True
        run["supervisor_exit"] = rc
    finally:
        for p in load:
            p.kill()
        if sup.poll() is None:
            sup.kill()
            sup.wait()
        mon.stop()
        mon.join(10)
        out.close()
        err.close()
        shutil.rmtree(rt, ignore_errors=True)
        with open(os.path.join(raw, "run.json"), "w") as f:
            json.dump(run, f, indent=1)

    flog_files = sorted(os.path.join(logdir, n) for n in os.listdir(logdir))
    windows = {k: tuple(v) for k, v in run["windows"].items()}
    margs = ["--flog", *flog_files, "--stdout", os.path.join(raw, "supervisor.stdout"),
             "--injections", os.path.join(raw, "injections.jsonl"), "--monitor", os.path.join(raw, "monitor.jsonl"),
             "--out-json", os.path.join(a.out, "summary.json"), "--out-text", os.path.join(a.out, "summary.txt")]
    for k, (lo, hi) in windows.items():
        margs += ["--window", f"{k}:{lo}:{hi}"]
    with open(os.path.join(a.out, "analyze-command.txt"), "w") as f:
        f.write("python3 tools/eval/mech_e.py " + " ".join(margs) + "\n")
    mech_e.main(margs)
    return 0 if rc == 0 else 2


if __name__ == "__main__":
    sys.exit(main())
