#!/usr/bin/env python3
"""Fault injector for Mechanism E experiments (S10.3, #39).

Finds the supervisor's current child for a role through /proc, records the
injection, then signals it:

  crash  SIGKILL (the process dies at once; the supervisor must notice)
  hang   SIGSTOP (the process stays alive but silent; only missed heartbeats
         reveal it; the supervisor's SIGKILL also ends a stopped process)

Each record (one JSON line) carries the injection id, kind, target role,
PID, process starttime, the instance from the target's --instance argument,
and ``mono_ns``: CLOCK_MONOTONIC read immediately BEFORE the signal, the same
clock as the fallback log, so detection latency = event mono - mono_ns. The
signal outcome is recorded; a failed signal is a failed injection, not a
trial.

Usage: ocinject.py --root-pid PID --role light|distance|hub --kind crash|hang
                   --id ID --out injections.jsonl [--origin SIMULATED|LIVE]
"""
from __future__ import annotations

import argparse
import json
import os
import signal
import sys

import ocmon

SIGNALS = {"crash": signal.SIGKILL, "hang": signal.SIGSTOP}


def find_child(root_pid: int, role: str, proc: str = "/proc") -> tuple[int, int, int | None] | None:
    """(pid, starttime, instance) of the root's running child with this role, or None.

    More than one live candidate (e.g. an old process not yet reaped) is
    ambiguous and also returns None: the caller must not guess a target."""
    found = []
    for pid in ocmon.children_of(root_pid, proc):
        r, inst = ocmon.read_role(pid, proc)
        st = ocmon.read_stat(pid, proc)
        if r == role and st is not None and st["state"] not in ("Z", "X", "T", "t"):
            found.append((pid, st["starttime"], inst))
    return found[0] if len(found) == 1 else None


def inject(root_pid: int, role: str, kind: str, inj_id: str, origin: str, out, proc: str = "/proc",
           kill=os.kill) -> dict:
    target = find_child(root_pid, role, proc)
    rec = {"type": "injection", "id": inj_id, "kind": kind, "comp": role, "origin": origin,
           "root_pid": root_pid}
    if target is None:
        rec.update(ok=False, error="no unique running target", mono_ns=ocmon.mono_ns())
    else:
        pid, start, inst = target
        rec.update(pid=pid, starttime=start, inst=inst, signal=SIGNALS[kind].name)
        rec["mono_ns"] = ocmon.mono_ns()
        try:
            kill(pid, SIGNALS[kind])
            rec["ok"] = True
        except OSError as e:
            rec.update(ok=False, error=f"{type(e).__name__}: {e.errno}")
        rec["after_mono_ns"] = ocmon.mono_ns()
    out.write(json.dumps(rec) + "\n")
    out.flush()
    return rec


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--root-pid", type=int, required=True)
    ap.add_argument("--role", choices=["light", "distance", "hub"], required=True)
    ap.add_argument("--kind", choices=sorted(SIGNALS), required=True)
    ap.add_argument("--id", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--origin", default="SIMULATED", choices=["SIMULATED", "LIVE"])
    a = ap.parse_args(argv)
    with open(a.out, "a") as out:
        rec = inject(a.root_pid, a.role, a.kind, a.id, a.origin, out)
    print(json.dumps(rec))
    return 0 if rec.get("ok") else 1


if __name__ == "__main__":
    sys.exit(main())
