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

Identity (C4, review R6): the signal is sent through a pidfd, never by PID.
After pidfd_open the target's starttime, parent and role are read again; a
pidfd always names the process that held the PID when it was opened, so a
match proves the signal reaches the chosen process even if the PID is
recycled afterwards. Any mismatch, a changed root (optional
--root-starttime) or a host without pidfd support (Linux >= 5.3, Python >=
3.9) fails closed: nothing is signalled and the record says why.

Usage: ocinject.py --root-pid PID [--root-starttime N] --role light|distance|hub
                   --kind crash|hang --id ID --out injections.jsonl [--origin SIMULATED|LIVE]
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


class PidfdOps:
    """The real pidfd calls; tests substitute a fake with the same methods."""

    def available(self) -> bool:
        return hasattr(os, "pidfd_open") and hasattr(signal, "pidfd_send_signal")

    def open(self, pid: int) -> int:
        return os.pidfd_open(pid)

    def send(self, fd: int, sig: int) -> None:
        signal.pidfd_send_signal(fd, sig)

    def close(self, fd: int) -> None:
        os.close(fd)


def _same_target(pid: int, root_pid: int, role: str, starttime: int, proc: str) -> bool:
    st = ocmon.read_stat(pid, proc)
    return (st is not None and st["starttime"] == starttime and st["ppid"] == root_pid
            and st["state"] not in ("Z", "X", "T", "t") and ocmon.read_role(pid, proc)[0] == role)


def inject(root_pid: int, role: str, kind: str, inj_id: str, origin: str, out, proc: str = "/proc",
           pidfd=None, root_starttime: int | None = None) -> dict:
    ops = pidfd if pidfd is not None else PidfdOps()
    rec = {"type": "injection", "id": inj_id, "kind": kind, "comp": role, "origin": origin,
           "root_pid": root_pid, "via": "pidfd"}
    if root_starttime is not None:
        rec["root_starttime"] = root_starttime
    target = None
    if not ops.available():
        rec.update(ok=False, error="pidfd signalling unavailable (fail closed)")
    elif root_starttime is not None and (ocmon.read_stat(root_pid, proc) or {}).get("starttime") != root_starttime:
        rec.update(ok=False, error="root identity changed")
    else:
        target = find_child(root_pid, role, proc)
        if target is None:
            rec.update(ok=False, error="no unique running target")
    if target is None:
        rec["mono_ns"] = ocmon.mono_ns()
    else:
        pid, start, inst = target
        rec.update(pid=pid, starttime=start, inst=inst, signal=SIGNALS[kind].name)
        fd = None
        try:
            fd = ops.open(pid)
            if not _same_target(pid, root_pid, role, start, proc):
                rec.update(ok=False, error="target identity changed before signal", mono_ns=ocmon.mono_ns())
            else:
                rec["mono_ns"] = ocmon.mono_ns()
                ops.send(fd, SIGNALS[kind])
                rec["ok"] = True
        except OSError as e:
            rec.update(ok=False, error=f"{type(e).__name__}: {e.errno}")
            rec.setdefault("mono_ns", ocmon.mono_ns())
        finally:
            if fd is not None:
                ops.close(fd)
        rec["after_mono_ns"] = ocmon.mono_ns()
    out.write(json.dumps(rec) + "\n")
    out.flush()
    return rec


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--root-pid", type=int, required=True)
    ap.add_argument("--root-starttime", type=int, help="refuse unless the root still has this starttime")
    ap.add_argument("--role", choices=["light", "distance", "hub"], required=True)
    ap.add_argument("--kind", choices=sorted(SIGNALS), required=True)
    ap.add_argument("--id", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--origin", default="SIMULATED", choices=["SIMULATED", "LIVE"])
    a = ap.parse_args(argv)
    with open(a.out, "a") as out:
        rec = inject(a.root_pid, a.role, a.kind, a.id, a.origin, out, root_starttime=a.root_starttime)
    print(json.dumps(rec))
    return 0 if rec.get("ok") else 1


if __name__ == "__main__":
    sys.exit(main())
