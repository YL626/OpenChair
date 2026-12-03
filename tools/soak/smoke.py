#!/usr/bin/env python3
"""Short SIMULATED process-level smoke test of the soak runner (S10.4; about 3 min).

  smoke.py --exe ABS_PATH_TO_OPENCHAIR [--out DIR]

Runs the real runner, launcher and supervisor with SIMULATED input:

  A  uninterrupted rehearsal (70 s, light crash + hub crash). While it runs:
     a second `start` with the same configuration must be refused by the
     instance lock (exit 75, nothing launched), and `resume A` must be refused
     because A's runner holds the run.
  B  runner interruption (45 s, light crash + distance crash): the runner is
     SIGKILLed after the first fault; the supervisor must keep running;
     `resume B` reattaches, must not repeat the first fault, delivers the
     second, stops, and records the exit status as unavailable.

Expectations are checked and written to OUT/smoke-report.json; exit 0 only if
all hold. HOST-GENERATED, SIMULATED: this exercises the tooling, it is not
soak evidence and never Raspberry Pi evidence.
"""
from __future__ import annotations

import argparse
import json
import os
import signal
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
OCSOAK = os.path.join(HERE, "ocsoak.py")
VERDICT = os.path.join(HERE, "soak_verdict.py")


def jl(path):
    if not os.path.exists(path):
        return []
    with open(path) as f:
        return [json.loads(x) for x in f if x.strip()]


def wait_for(pred, timeout, step=0.2):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        if pred():
            return True
        time.sleep(step)
    return False


def write_env(path, exe, base):
    with open(path, "w") as f:
        f.write(f"OC_EXE={exe}\nOC_INPUT=sim\nOC_RUNTIME_DIR={base}/rt\nOC_LOG_DIR={base}/unused-log\n"
                f"OC_STORE_DIR={base}/store\nOC_LOCK={base}/instance.lock\nOC_HB_LOG_MS=2000\n"
                f"OC_CHILD_STAT_MS=1000\n")


def start(env, run, duration, schedule, logf):
    return subprocess.Popen([sys.executable, OCSOAK, "start", "--env", env, "--run-dir", run, "--rehearsal",
                             "--duration-s", str(duration), "--schedule", schedule, "--monitor-interval-s", "1",
                             "--settle-s", "3", "--max-postpone-s", "20", "--reserve-bytes", str(64 << 20)],
                            stdout=logf, stderr=subprocess.STDOUT)


def verdict(run):
    p = subprocess.run([sys.executable, VERDICT, run], capture_output=True, text=True)
    with open(os.path.join(run, "derived", "summary.json")) as f:
        return p.returncode, json.load(f)


def check_status(res, cid):
    return next(r["status"] for r in res["checks"] if r["id"] == cid)


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--exe", required=True)
    ap.add_argument("--out")
    a = ap.parse_args(argv)
    out = os.path.abspath(a.out or tempfile.mkdtemp(prefix="ocsoak-smoke."))
    os.makedirs(out, exist_ok=True)
    base = tempfile.mkdtemp(prefix="ocs.", dir="/tmp")         # AF_UNIX paths must stay short
    env = os.path.join(out, "smoke.env")
    write_env(env, a.exe, base)
    exp: list[dict] = []

    def expect(name, ok, detail=None):
        exp.append({"expectation": name, "ok": bool(ok), "detail": detail})
        print(f"{'ok  ' if ok else 'FAIL'} {name}" + ("" if detail is None else f"  {detail}"), flush=True)

    log = open(os.path.join(out, "console.txt"), "a")
    # ---- A: uninterrupted run, concurrent launch and resume refused
    run_a = os.path.join(out, "A")
    pa = start(env, run_a, 70, "light:crash:15,hub:crash:40", log)
    started = wait_for(lambda: any(r["type"] == "STARTUP" for r in jl(os.path.join(run_a, "raw/runner.jsonl"))), 60)
    expect("A: supervisor reached STARTUP_COMPLETE", started)
    run_c = os.path.join(out, "C-concurrent")
    pc = start(env, run_c, 30, "light:crash:10", log)
    rc_c = pc.wait(timeout=60)
    lf = [r for r in jl(os.path.join(run_c, "raw/runner.jsonl")) if r["type"] == "LAUNCH_FAILED"]
    expect("C: concurrent launch refused by the instance lock (exit 75)", rc_c == 75 and lf and lf[0]["locked"],
           {"exit": rc_c})
    rr = subprocess.run([sys.executable, OCSOAK, "resume", run_a], capture_output=True, text=True, timeout=30)
    expect("A: second runner on the same run refused", rr.returncode == 75, rr.stderr.strip())
    rc_a = pa.wait(timeout=180)
    expect("A: runner finished", rc_a == 0, {"exit": rc_a})
    vrc, va = verdict(run_a)
    graded_cfg = check_status(va, "graded_configuration")
    others = {r["id"]: r["status"] for r in va["checks"]
              if r["class"] != "performance" and r["id"] != "graded_configuration"}
    expect("A: every course/project check PASS except build identity", all(v == "PASS" for v in others.values()),
           others)
    expect("A: verdict is a rehearsal verdict, never a graded pass", va["verdict"].startswith("REHEARSAL-")
           and not va["graded"], va["verdict"])
    expect("A: unidentified development build reported (REVIEW)", graded_cfg in ("REVIEW", "PASS"), graded_cfg)
    expect("A: storage growth measured for the disk projection",
           (va["facts"].get("evidence_bytes_per_hour") or 0) > 0, va["facts"].get("evidence_bytes_per_hour"))
    inj_a = [r for r in jl(os.path.join(run_a, "raw/injections.jsonl")) if r["type"] == "injection"]
    expect("A: both faults delivered once through pidfd", [(r["id"], r["ok"], r["via"]) for r in inj_a] ==
           [("f1", True, "pidfd"), ("f2", True, "pidfd")])

    # ---- B: runner killed after the first fault, then resumed
    run_b = os.path.join(out, "B")
    pb = start(env, run_b, 45, "light:crash:10,distance:crash:25", log)
    got_f1 = wait_for(lambda: any(r["type"] == "injection" and r["id"] == "f1"
                                  for r in jl(os.path.join(run_b, "raw/injections.jsonl"))), 90)
    expect("B: first fault delivered before the runner is killed", got_f1)
    launch = next(r for r in jl(os.path.join(run_b, "raw/runner.jsonl")) if r["type"] == "LAUNCH")
    pb.send_signal(signal.SIGKILL)
    pb.wait()
    time.sleep(2.0)
    alive = os.path.exists(f"/proc/{launch['pid']}") and open(f"/proc/{launch['pid']}/stat").read().split()[2] != "Z"
    expect("B: supervisor survives the runner's death", alive)
    rb = subprocess.run([sys.executable, OCSOAK, "resume", run_b], stdout=log, stderr=subprocess.STDOUT,
                        timeout=180)
    expect("B: resumed runner finished", rb.returncode == 0, {"exit": rb.returncode})
    inj_b = jl(os.path.join(run_b, "raw/injections.jsonl"))
    att = [r["id"] for r in inj_b if r["type"] == "ATTEMPT"]
    expect("B: no fault repeated after resume", att == ["f1", "f2"], att)
    rec_b = jl(os.path.join(run_b, "raw/runner.jsonl"))
    exits = [r for r in rec_b if r["type"] == "SUPERVISOR_EXIT"]
    expect("B: exit status recorded as unavailable, not invented",
           len(exits) == 1 and exits[0]["source"] == "unavailable" and exits[0]["returncode"] is None, exits)
    expect("B: reattachment recorded with the same boot ID",
           any(r["type"] == "ATTACH" and r["gen"] == 1 for r in rec_b) and len({r["boot_id"] for r in rec_b if "boot_id" in r}) == 1)
    vrc_b, vb = verdict(run_b)
    expect("B: verdict INCOMPLETE (orderly end unproven), faults recovered",
           vb["verdict"] == "REHEARSAL-INCOMPLETE" and check_status(vb, "orderly_end") == "INCOMPLETE"
           and check_status(vb, "injected_fault_recovered") == "PASS"
           and check_status(vb, "all_planned_faults") == "PASS", vb["verdict"])
    log.close()
    ok = all(e["ok"] for e in exp)
    with open(os.path.join(out, "smoke-report.json"), "w") as f:
        json.dump({"ok": ok, "evidence_class": "HOST-GENERATED, SIMULATED", "expectations": exp,
                   "runtime_base": base}, f, indent=1)
    print(f"soak smoke: {'PASS' if ok else 'FAIL'} ({sum(e['ok'] for e in exp)}/{len(exp)}); out={out}")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
