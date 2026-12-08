"""Synthetic soak run directories for the verdict tests (no processes).

A Synth holds a complete, passing graded run as plain Python records; tests
change one thing and write it with `write(dir)`. Times are seconds after an
arbitrary boot origin; the fallback log is renumbered in time order on write
(so removing an event does not create a sequence gap unless asked).
"""
from __future__ import annotations

import json
import os

import ocsoak

T0 = 1000.0                    # boot-relative origin of the run (s)
H = 3600.0
SESS = "00000000000000aa"
BOOT = "boot-1"


def mono(t: float) -> int:
    return int(round((T0 + t) * 1e9))


class Synth:
    def __init__(self, duration_s: float = 48.5 * H, graded: bool = True, input_mode: str = "live",
                 hb_s: float = 600.0, mon_s: float = 240.0, schedule=ocsoak.GRADED_SCHEDULE,
                 workload: str | None = "fixed-target", distance_target: bool = True):
        self.duration = duration_s
        # Stage 2B: distance_target=False is a healthy device with nothing in front of the VL6180X
        # (NO_RANGE): never SENSOR_VALID for distance, SYSTEM_STATE valid_d=0 partial service=ok.
        self.distance_target = distance_target
        self.stdout: list[str] = []                       # set after the events (final hub instance)
        self.ui_lines: list[str] = []                     # Stage 2C: one UI_START per hub instance
        self.flog: list[dict] = []
        self.runner: list[dict] = []
        self.inj: list[dict] = []
        self.mon: list[dict] = []
        self.seq_gap_after: int | None = None
        self.extra_sess_at: float | None = None
        self.meta = {"format": "ocsoak-run-1", "run_id": "r1", "mode": "graded" if graded else "rehearsal",
                     "graded": graded, "input": input_mode, "origin": "LIVE" if input_mode == "live" else "SIMULATED",
                     "planned_duration_s": duration_s, "min_duration_s": 48 * H if graded else duration_s,
                     "schedule": [list(x) for x in schedule], "hb_log_ms": int(hb_s * 1000), "ui": "pitft3",
                     "headless_approved": False, "exe": "/x/openchair", "exe_sha256": "abc",
                     "build_problems": [], "boot_id": BOOT, "store_dir": "/x/store", "settle_s": 120.0}
        if workload is not None:
            self.meta["workload"] = workload
        self.pid = {"supervisor": 500}
        self.inst = {}
        self.next_pid, self.next_inst = 501, 1
        self.origin = "LIVE" if input_mode == "live" else "SIMULATED"
        self._build(hb_s, mon_s)

    # -- primitives
    def ev(self, t, ev, comp="supervisor", inst=None, pid=None, msg="x", origin="NONE"):
        self.flog.append({"t": t, "ev": ev, "comp": comp, "inst": inst, "pid": pid, "msg": msg, "origin": origin})

    def rr(self, t, typ, **kv):
        self.runner.append({"type": typ, "run_id": "r1", "mono_ns": mono(t), "wall": 1.7e9 + t,
                            "boot_id": BOOT, "gen": 0, **kv})

    def spawn(self, t, comp):
        inst, pid = self.next_inst, self.next_pid
        self.next_inst += 1
        self.next_pid += 1
        self.inst[comp], self.pid[comp] = inst, pid
        self.ev(t, "SPAWN", comp, inst, pid, "exec=ok")
        self.ev(t + 0.01, "CHILD_READY", comp, inst, pid)
        if comp == "hub":
            self.ev(t + 0.02, "STORE_RECOVER", comp, inst, pid, "ok=1")
            self.ui_lines.append("UI_START mode=pitft3 keys=/dev/gpiochip0:UP=1,DOWN=2,ENTER=3:active-low:pull-up "
                                 "screen=/dev/fb1 cols=20 rows=10 cached=0 stale=0 stale_capped=0\n")
        else:
            self.ev(t + 0.05, "PIPELINE_UP", comp, inst, pid, origin=self.origin)
            if comp != "distance" or self.distance_target:
                self.ev(t + 0.06, "SENSOR_VALID", comp, inst, pid, origin=self.origin)
        return inst

    def state(self, ready: bool) -> str:
        """A SYSTEM_STATE message in the supervisor's format."""
        vd = 1 if self.distance_target else 0
        full = ready and vd == 1
        r = "READY" if ready else "BACKOFF"
        return (f"hub=READY light={r} distance=READY pipeline_l={int(ready)} pipeline_d=1 valid_l={int(ready)} "
                f"valid_d={vd} storage=ok {'complete' if full else 'partial'} reader_l={'ok' if ready else 'down'} "
                f"reader_d=ok service={'ok' if ready else 'partial'}")

    # -- the whole run
    def _build(self, hb_s, mon_s):
        S, stop = 5.0, 5.0 + self.duration
        self.start, self.stop = S, stop
        self.rr(0.0, "LAUNCH", pid=500, starttime=1, cmdline="openchair --role supervisor")
        self.ev(0.0, "LOG_OPEN", "fallback_log", msg="reason=start")
        self.ev(0.01, "SUPERVISOR_START", pid=500, msg="input=live", origin=self.origin)
        for c in ("hub", "light", "distance"):
            self.spawn(1.0, c)
        self.ev(4.0, "SYSTEM_STATE", pid=500, msg=self.state(True), origin=self.origin)
        self.ev(S, "STARTUP_COMPLETE", pid=500, msg="sensors_valid=1", origin=self.origin)
        self.rr(S + 0.1, "STARTUP", flog_mono_ns=mono(S), sess=SESS)
        self.rr(S + 1, "DISK", free=10**10, used=1000, rate_bph=0.0, decision="ok")
        faults = {}
        for fid, comp, kind, off in self.meta["schedule"]:
            faults[S + off] = (fid, comp, kind)
        t, k = S + hb_s, 0
        counters = {}
        events_t = sorted(faults)
        while t <= stop:
            while events_t and events_t[0] <= t:
                ft = events_t.pop(0)
                self.fault(ft, *faults[ft])
            for c in ("hub", "light", "distance"):
                key = (c, self.inst[c])
                counters[key] = counters.get(key, 0) + 10
                n = counters[key]
                self.ev(t, "HB_SUMMARY", c, self.inst[c], self.pid[c],
                        f"state=READY hb={n} gaps=0 stale=0 age_ms=10 rss_kib=2400 c0={n} c1={n} c2=0 c3=0 c4=0")
            t += hb_s
            k += 1
        for ft in events_t:
            self.fault(ft, *faults[ft])
        m = S - 1
        while m <= stop + 1:
            self.mon_round(m)
            m += mon_s
        self.mon.insert(0, {"type": "header", "tool": "ocsoak", "run_id": "r1", "gen": 0, "boot_id": BOOT,
                            "clk_tck": 100, "root_pid": 500, "root_starttime": 1, "interval_s": mon_s,
                            "start_mono_ns": mono(S - 1)})
        self.rr(stop - 0.01, "STOP", reason="PLANNED")
        self.ev(stop, "SUPERVISOR_STOPPING", pid=500, msg="reason=SIGTERM")
        self.stdout = [f"STORE_CLOSE rc=0 diag_saved=0 diag_unsaved=0 diag_quota=0 inst={self.inst['hub']}\n"]
        self.ev(stop + 0.45, "STORAGE_FINAL", "hub", self.inst["hub"], self.pid["hub"],
                "storage=unknown status=closed final_heartbeat=1")
        self.ev(stop + 0.5, "SUPERVISOR_COUNTERS", pid=500, msg="events=1")
        self.ev(stop + 0.6, "SUPERVISOR_STOP", pid=500,
                msg="exit=0 shutdown=clean exited=3 killed=0 kill_pending=0 failed=0")
        self.ev(stop + 0.7, "LOG_CLOSE", "fallback_log")
        self.rr(stop + 1, "SUPERVISOR_EXIT", source="waitpid", returncode=0)
        self.rr(stop + 2, "FINALIZED", binary_sha256_end="abc", flog_inodes=1)

    def mon_round(self, t):
        for c, role in (("supervisor", "supervisor"), ("hub", "hub"), ("light", "light"), ("distance", "distance")):
            if c in self.pid:
                self.mon.append({"type": "proc", "mono_ns": mono(t), "pid": self.pid[c], "starttime": self.pid[c],
                                 "ppid": 1 if c == "supervisor" else 500, "role": role,
                                 "inst": self.inst.get(c), "state": "S", "utime": int(t), "stime": 0,
                                 "threads": 1, "rss_kib": 2400, "fds": 9, "gen": 0})

    def fault(self, t, fid, comp, kind):
        inst, pid = self.inst[comp], self.pid[comp]
        self.inj.append({"type": "ATTEMPT", "id": fid, "comp": comp, "kind": kind, "mono_ns": mono(t - 0.001)})
        self.inj.append({"type": "injection", "id": fid, "kind": kind, "comp": comp, "inst": inst, "pid": pid,
                         "starttime": pid, "mono_ns": mono(t), "ok": True, "origin": self.origin, "via": "pidfd"})
        if kind == "hang":
            self.ev(t + 3.0, "RECOVERY_STATE", comp, inst, pid, "from=READY to=KILLING reason=HANG")
            self.ev(t + 3.01, "CHILD_KILLED", comp, inst, pid, "reason=HANG")
            self.ev(t + 3.02, "DEGRADED", comp, inst, pid, "reason=hang")
            self.ev(t + 3.03, "RECOVERY_STATE", comp, inst, pid, "from=KILLING to=BACKOFF reason=HANG "
                    "fails_in_window=1 next_delay_ms=1000")
            base = t + 4.0
        else:
            self.ev(t + 0.001, "CONTROL_EOF", comp, inst, pid)
            self.ev(t + 0.002, "CHILD_EXIT", comp, inst, pid, "status=signal:9")
            self.ev(t + 0.003, "DEGRADED", comp, inst, pid, "reason=child_exit")
            self.ev(t + 0.004, "RECOVERY_STATE", comp, inst, pid, "from=READY to=BACKOFF reason=CRASH "
                    "fails_in_window=1 next_delay_ms=1000")
            base = t + 1.0
        self.ev(base - 0.5, "SYSTEM_STATE", pid=500, msg=self.state(False), origin=self.origin)
        self.spawn(base, comp)
        if comp == "hub":
            for r in ("light", "distance"):
                self.ev(base + 0.1, "PIPELINE_UP", r, self.inst[r], self.pid[r], origin=self.origin)
                if r != "distance" or self.distance_target:
                    self.ev(base + 0.2, "SENSOR_VALID", r, self.inst[r], self.pid[r], origin=self.origin)
        self.ev(base + 0.3, "SYSTEM_STATE", pid=500, msg=self.state(True), origin=self.origin)

    # -- mutations used by tests
    def drop(self, pred) -> int:
        n = len(self.flog)
        self.flog = [e for e in self.flog if not pred(e)]
        return n - len(self.flog)

    def drop_mon(self, t_from, t_to):
        self.mon = [r for r in self.mon if r["type"] != "proc" or not mono(t_from) <= r["mono_ns"] <= mono(t_to)]

    # -- output
    def flog_text(self) -> str:
        out, seq = [], 0
        for e in sorted(self.flog, key=lambda e: e["t"]):
            if self.seq_gap_after is not None and seq == self.seq_gap_after + 1:
                seq += 3
            m = mono(e["t"])
            sess = SESS if self.extra_sess_at is None or e["t"] < self.extra_sess_at else "00000000000000bb"
            inst = "-" if e["inst"] is None else e["inst"]
            pid = "-" if e["pid"] is None else e["pid"]
            out.append(f"OCFL1 seq={seq} mono={m // 10**9}.{m % 10**9:09d} wall={1700000000 + int(e['t'])}.000 "
                       f"sess={sess} ev={e['ev']} comp={e['comp']} inst={inst} pid={pid} kind=SYSTEM "
                       f"origin={e['origin']} inj=0 msg={e['msg']}\n")
            seq += 1
        return "".join(out)

    def write(self, run: str, sums: bool = True) -> str:
        for d in ("meta", "raw/flog", "app-log"):
            os.makedirs(os.path.join(run, d), exist_ok=True)
        with open(os.path.join(run, "meta", "run.json"), "w") as f:
            json.dump(self.meta, f)
        with open(os.path.join(run, "raw", "flog", "0001-ino1"), "w") as f:
            f.write(self.flog_text())
        for name, recs in (("runner.jsonl", self.runner), ("injections.jsonl", self.inj),
                           ("monitor.jsonl", self.mon)):
            with open(os.path.join(run, "raw", name), "w") as f:
                f.writelines(json.dumps(r) + "\n" for r in recs)
        with open(os.path.join(run, "raw", "supervisor.stdout"), "w") as f:
            f.writelines(self.ui_lines + self.stdout)
        open(os.path.join(run, "raw", "supervisor.stderr"), "w").close()
        if sums:
            ocsoak.write_sums(run)
        return run
