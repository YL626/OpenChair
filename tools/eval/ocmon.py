#!/usr/bin/env python3
"""External /proc monitor for the supervisor and its children (S10.3, #39).

Samples, every interval, the root process (the supervisor) and every process
whose parent is the root: CPU ticks, RSS, open descriptors, threads, state,
and the OpenChair role and instance from the command line. One JSON object per
process per sample, stamped with CLOCK_MONOTONIC ns (the clock of the
fallback log's ``mono=``), so samples line up with logged events.

Process identity is (pid, starttime): a recycled PID is a different process,
and CPU is computed only between samples of one identity. A process that
exits between two reads is skipped for that round and counted.

Reusable by the soak tooling: ``Monitor`` runs in a thread; ``summarize``
turns the records into per-process and per-role resource figures.

Usage: ocmon.py --root-pid PID --out FILE [--interval-ms 500] [--duration-s N]
"""
from __future__ import annotations

import argparse
import json
import os
import platform
import sys
import threading
import time
from collections import defaultdict

CLK_TCK = os.sysconf("SC_CLK_TCK")


def mono_ns() -> int:
    return time.clock_gettime_ns(time.CLOCK_MONOTONIC)


def read_stat(pid: int, proc: str = "/proc") -> dict | None:
    """Fields of /proc/<pid>/stat (proc(5)); None if the process is gone."""
    try:
        with open(f"{proc}/{pid}/stat", "r") as f:
            data = f.read()
    except (FileNotFoundError, ProcessLookupError, PermissionError):
        return None
    # comm may contain spaces and ')': split at the LAST ')'
    head, _, rest = data.rpartition(")")
    comm = head.partition("(")[2]
    f = rest.split()
    # f[0] is field 3 (state); field k is f[k - 3]
    return {"comm": comm, "state": f[0], "ppid": int(f[1]), "utime": int(f[11]), "stime": int(f[12]),
            "threads": int(f[17]), "starttime": int(f[19])}


def read_rss_kib(pid: int, proc: str = "/proc") -> int | None:
    try:
        with open(f"{proc}/{pid}/status", "r") as f:
            for line in f:
                if line.startswith("VmRSS:"):
                    return int(line.split()[1])
    except (FileNotFoundError, ProcessLookupError, PermissionError):
        return None
    return 0          # no VmRSS line: a zombie has no memory


def count_fds(pid: int, proc: str = "/proc") -> int | None:
    try:
        return len(os.listdir(f"{proc}/{pid}/fd"))
    except (FileNotFoundError, ProcessLookupError, PermissionError):
        return None


def read_role(pid: int, proc: str = "/proc") -> tuple[str | None, int | None]:
    try:
        with open(f"{proc}/{pid}/cmdline", "rb") as f:
            argv = f.read().split(b"\0")
    except (FileNotFoundError, ProcessLookupError, PermissionError):
        return None, None
    argv = [a.decode("utf-8", "replace") for a in argv]
    role = inst = None
    for i, a in enumerate(argv[:-1]):
        if a == "--role":
            role = argv[i + 1]
        elif a == "--instance":
            try:
                inst = int(argv[i + 1])
            except ValueError:
                inst = None
    return role, inst


def children_of(root: int, proc: str = "/proc") -> list[int]:
    out = []
    for name in os.listdir(proc):
        if not name.isdigit():
            continue
        st = read_stat(int(name), proc)
        if st is not None and st["ppid"] == root:
            out.append(int(name))
    return sorted(out)


def sample(root: int, proc: str = "/proc") -> tuple[list[dict], int]:
    """One round: records for root + direct children, and how many vanished mid-read."""
    t = mono_ns()
    recs, vanished = [], 0
    for pid in [root] + children_of(root, proc):
        st = read_stat(pid, proc)
        rss = read_rss_kib(pid, proc)
        fds = count_fds(pid, proc)
        role, inst = read_role(pid, proc)
        if st is None or rss is None:
            vanished += 1
            continue
        recs.append({"type": "proc", "mono_ns": t, "pid": pid, "starttime": st["starttime"],
                     "ppid": st["ppid"], "role": role or st["comm"], "inst": inst, "state": st["state"],
                     "utime": st["utime"], "stime": st["stime"], "threads": st["threads"],
                     "rss_kib": rss, "fds": fds})
    return recs, vanished


class Monitor(threading.Thread):
    """Samples until stop() or the root process disappears; writes JSON lines."""

    def __init__(self, root_pid: int, out_path: str, interval_s: float = 0.5, proc: str = "/proc"):
        super().__init__(daemon=True)
        self.root, self.out_path, self.interval, self.proc = root_pid, out_path, interval_s, proc
        self._halt = threading.Event()
        self.rounds = self.vanished = 0

    def stop(self):
        self._halt.set()

    def run(self):
        with open(self.out_path, "w") as out:
            out.write(json.dumps({"type": "header", "tool": "ocmon", "clk_tck": CLK_TCK, "root_pid": self.root,
                                  "interval_s": self.interval, "host": platform.node(),
                                  "kernel": platform.release(), "start_mono_ns": mono_ns()}) + "\n")
            next_t = time.monotonic()
            while not self._halt.is_set():
                recs, vanished = sample(self.root, self.proc)
                self.rounds += 1
                self.vanished += vanished
                for r in recs:
                    out.write(json.dumps(r) + "\n")
                out.flush()
                if not any(r["pid"] == self.root for r in recs):
                    break                      # the supervisor is gone
                next_t += self.interval
                self._halt.wait(max(0.0, next_t - time.monotonic()))
            out.write(json.dumps({"type": "footer", "rounds": self.rounds, "vanished": self.vanished,
                                  "end_mono_ns": mono_ns()}) + "\n")


def summarize(records: list[dict], clk_tck: int = CLK_TCK, root_pid: int | None = None,
              steady: tuple[int, int] | None = None) -> dict:
    """Per-process (pid, starttime) and per-role resource figures.

    ``steady`` = (from_ns, to_ns): the supervisor's descriptor and RSS growth
    are taken only from samples inside it (after start-up completed, before
    shutdown began), so opening the children's channels at start is not
    reported as growth. Children are compared by their maximum descriptor
    count, which a final sample taken during shutdown cannot lower."""
    procs: dict[tuple, list[dict]] = defaultdict(list)
    for r in records:
        if r.get("type") == "proc":
            procs[(r["pid"], r["starttime"])].append(r)
    per_proc = []
    for (pid, start), rs in procs.items():
        rs.sort(key=lambda r: r["mono_ns"])
        a, b = rs[0], rs[-1]
        dt = (b["mono_ns"] - a["mono_ns"]) / 1e9
        dticks = (b["utime"] + b["stime"]) - (a["utime"] + a["stime"])
        fds = [r["fds"] for r in rs if r["fds"] is not None]
        rss = [r["rss_kib"] for r in rs]
        per_proc.append({
            "pid": pid, "starttime": start, "role": a["role"], "inst": a["inst"], "samples": len(rs),
            "first_mono_ns": a["mono_ns"], "last_mono_ns": b["mono_ns"],
            "cpu_pct": (100.0 * dticks / clk_tck / dt) if dt > 0 else None,
            "rss_kib": {"first": rss[0], "last": rss[-1], "min": min(rss), "max": max(rss)},
            "fds": {"first": fds[0], "last": fds[-1], "min": min(fds), "max": max(fds)} if fds else None,
            "threads_max": max(r["threads"] for r in rs),
        })
    per_proc.sort(key=lambda p: p["first_mono_ns"])
    roles: dict[str, list[dict]] = defaultdict(list)
    for p in per_proc:
        roles[p["role"]].append(p)
    per_role = {}
    for role, ps in roles.items():
        fmax = [p["fds"]["max"] for p in ps if p["fds"] is not None]
        per_role[role] = {
            "processes": len(ps),
            "instances": [p["inst"] for p in ps],
            "rss_kib_max": max(p["rss_kib"]["max"] for p in ps),
            "cpu_pct_max": max((p["cpu_pct"] for p in ps if p["cpu_pct"] is not None), default=None),
            "fds_max_by_process": fmax,
            "fds_constant_across_processes": len(set(fmax)) <= 1,
        }
    out = {"processes": per_proc, "roles": per_role}
    if root_pid is not None:
        rs = sorted((r for r in records if r.get("type") == "proc" and r["pid"] == root_pid),
                    key=lambda r: r["mono_ns"])
        if steady is not None:
            rs = [r for r in rs if steady[0] <= r["mono_ns"] < steady[1]]
        fds = [r["fds"] for r in rs if r["fds"] is not None]
        if rs:
            out["supervisor"] = {
                "window": "steady" if steady is not None else "all", "samples": len(rs),
                "fds": {"first": fds[0], "last": fds[-1], "min": min(fds), "max": max(fds)} if fds else None,
                "fd_growth": (fds[-1] - fds[0]) if fds else None,
                "rss_kib": {"first": rs[0]["rss_kib"], "last": rs[-1]["rss_kib"],
                            "max": max(r["rss_kib"] for r in rs)},
                "rss_growth_kib": rs[-1]["rss_kib"] - rs[0]["rss_kib"],
                "cpu_pct": next((p["cpu_pct"] for p in per_proc if p["pid"] == root_pid), None)}
    return out


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--root-pid", type=int, required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--interval-ms", type=int, default=500)
    ap.add_argument("--duration-s", type=float, default=0.0, help="0 = until the root exits")
    a = ap.parse_args(argv)
    m = Monitor(a.root_pid, a.out, a.interval_ms / 1000.0)
    m.start()
    try:
        m.join(a.duration_s if a.duration_s > 0 else None)
    except KeyboardInterrupt:
        pass
    m.stop()
    m.join()
    print(f"ocmon: rounds={m.rounds} vanished={m.vanished} out={a.out}", file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main())
