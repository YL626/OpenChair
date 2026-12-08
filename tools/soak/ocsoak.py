#!/usr/bin/env python3
"""OpenChair soak runner (S10.4, #43): launch, observe, inject, stop, preserve.

  ocsoak.py start  --env ENV --run-dir RUN (--graded | --rehearsal) [options]
  ocsoak.py resume RUN       reattach after the runner itself was interrupted
  ocsoak.py stop   RUN       operator abort: orderly SIGTERM to the run's supervisor

Tooling only (Python, standard library); the measured system is the C
supervisor, hub and readers. Reuses tools/eval: ocmon (/proc samples),
ocinject (pidfd fault injection), oclog (fallback-log parsing).

Launch. The supervisor is started through deploy/openchair-run.sh with an
effective copy of ENV in which only OC_LOG_DIR is replaced (RUN/app-log), so
systemd and the soak use one configuration. The launcher holds the shared
instance lock (OC_LOCK) for the supervisor's lifetime; a concurrent launch
exits 75 and nothing starts. The supervisor runs in its own session with
stdout/stderr appended directly to RUN/raw/supervisor.{stdout,stderr}: a
runner crash or hangup neither signals it nor blocks its output. (Direct
file output avoids pipe backpressure; it does not remove disk I/O latency
or failure.)

Time. All durations use CLOCK_MONOTONIC of one boot. The graded duration is
measured by the verdict from the fallback log's STARTUP_COMPLETE to
SUPERVISOR_STOPPING; the runner schedules faults and the planned stop
relative to STARTUP_COMPLETE's mono, never from its own launch time.

Evidence. Raw files are append-only and never rewritten:
  meta/run.json            run identity (written once), build and host facts
  meta/openchair.env       effective launch configuration; meta/BUILDINFO
  raw/runner.jsonl         runner events (launch, startup, attach, disk, stop, exit)
  raw/injections.jsonl     fault ATTEMPT / POSTPONED / SKIPPED records + ocinject records
  raw/monitor.jsonl        ocmon /proc samples, one header per runner generation
  raw/flog/                hard links to every fallback-log inode observed
  raw/supervisor.stdout|stderr
  app-log/                 the supervisor's --log-dir (active + rotated files)
  SHA256SUMS               written at finalization over meta/, raw/, app-log/
Derived summaries (tools/soak/soak_verdict.py) go to RUN/derived only.

Fallback-log preservation. The supervisor rotates its log (4 x 4 MiB) and
discards the oldest file. Every COLLECT_S seconds the runner hard-links each
managed name into raw/flog/ (same filesystem, checked) and keeps one link per
inode. A link holds the inode, so a later discard only removes the name.
This is periodic: if more rotations than the log keeps happen between two
polls (a log storm), an inode can be discarded unseen. That is not prevented,
only detected: the verdict requires the log's sequence numbers to be
contiguous, and a gap makes the run INCOMPLETE.

Resume. A resumed runner reattaches only if the boot ID and the
supervisor's PID + starttime are unchanged; it never relaunches. It cannot
obtain the supervisor's exit status (it is not the parent): that is recorded
as unavailable, never invented, and the verdict marks the run INCOMPLETE.
RUN/runner.lock (flock) admits one runner per run. A fault whose ATTEMPT
record exists is never injected again; an ATTEMPT without an outcome record
is reported as an unknown outcome.

Disk guard. Risk mitigation, not a guarantee against ENOSPC: at start the
free space must cover twice the projected run consumption (measured
rehearsal rate) plus a reserve; during the run free space and growth are
checked every DISK_S seconds. Below the reserve the runner stops the
application in order (verdict FAIL: DISK_GUARD); a projection shortfall or a
sudden growth spike is recorded as a warning.
"""
from __future__ import annotations

import argparse
import contextlib
import dataclasses
import fcntl
import hashlib
import json
import os
import platform
import shutil
import signal
import subprocess
import sys
import time
import uuid

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "eval"))
import ocinject  # noqa: E402
import oclog  # noqa: E402
import ocmon  # noqa: E402

REPO = os.path.abspath(os.path.join(HERE, "..", ".."))
LAUNCHER = os.path.join(REPO, "deploy", "openchair-run.sh")
H = 3600.0
MIB = 1 << 20

# (id, component, kind, offset after STARTUP_COMPLETE in seconds)
GRADED_SCHEDULE = (("f1", "light", "crash", 8 * H), ("f2", "distance", "crash", 20 * H),
                   ("f3", "light", "hang", 32 * H), ("f4", "hub", "crash", 40 * H))
GRADED_PLANNED_S = 48.5 * H
GRADED_MIN_S = 48 * H
REHEARSAL_SCHEDULE = (("f1", "light", "crash", 600.0), ("f2", "distance", "crash", 1500.0),
                      ("f3", "light", "hang", 2400.0), ("f4", "hub", "crash", 3000.0))
REHEARSAL_PLANNED_S = H
LOCKED_EXIT = 75

# Unattended workloads (Stage 2B). Health never requires a distance target (a working VL6180X
# with nothing in front of it is NO_RANGE: healthy hardware, no valid measurement), so the
# runner's readiness and the verdict's recovery criteria come from the declared workload:
#   fixed-target  GRADED: a static, rigidly mounted matte target inside the placement window in
#                 front of the VL6180X, the light sensor in steady ambient light (no LED, no
#                 controller; automatic LIVE diagnosis stays disabled). Both readers give valid
#                 measurements, so every fault must show service AND valid-measurement recovery
#                 of both readers (the strongest criterion).
#   no-target     rehearsals only: nothing in front of the VL6180X. Service recovery for every
#                 fault, valid-measurement recovery for the light reader only; the distance
#                 reader's recovery is hardware/service recovery (NO_RANGE), never claimed as
#                 valid-measurement recovery.
# `expect_valid` lists the readers whose valid measurement the workload guarantees; `ready`
# lists the SYSTEM_STATE tokens that must all be on one line before a fault is injected.
WORKLOADS = {
    "fixed-target": {"expect_valid": ("light", "distance"),
                     "ready": ("service=ok", "valid_l=1", "valid_d=1")},
    "no-target": {"expect_valid": ("light",), "ready": ("service=ok", "valid_l=1")},
}
GRADED_WORKLOAD = "fixed-target"
# Stage 2C: the integrated physical UI (PiTFT framebuffer + GPIO buttons). The CLI
# modes (cli, cli3) drive the same state machine over FIFOs but are NOT the
# physical UI and never satisfy the graded UI requirement.
PHYSICAL_UI_MODES = ("pitft", "pitft3")


def workload_of(meta: dict) -> dict:
    """The run's workload; a run that does not declare one (older format) is held to the
    strongest criterion (fixed-target), never a weaker one."""
    return WORKLOADS.get(meta.get("workload"), WORKLOADS[GRADED_WORKLOAD])


def state_has(msg: str, tokens) -> bool:
    """Every token appears as a whole key=value word of one SYSTEM_STATE message."""
    words = set(msg.split())
    return all(t in words for t in tokens)
FLOG_NAMES = ("fallback.log",) + tuple(f"fallback.log.{k}" for k in range(1, 9))

COLLECT_S = 5.0
DISK_S = 60.0
RUNNER_HB_S = 300.0
STARTUP_TIMEOUT_S = 60.0
STOP_TIMEOUT_S = 60.0
STOP_RETRY_S = 5.0                 # an undelivered STOP SIGTERM is retried at this interval
ERROR_LOG_MAX = 100                # RUNNER_ERROR records kept per runner generation (then counted only)


# ------------------------------------------------------------------ helpers

def mono_ns() -> int:
    return time.clock_gettime_ns(time.CLOCK_MONOTONIC)


def boot_id() -> str:
    with open("/proc/sys/kernel/random/boot_id") as f:
        return f.read().strip()


def sha256_file(path: str) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 16), b""):
            h.update(chunk)
    return h.hexdigest()


def write_once(path: str, text: str) -> None:
    """Creates `path` atomically and never replaces an existing file: temp file,
    fsync, link(2) to the final name (fails with EEXIST), directory fsync."""
    tmp = path + ".tmp"
    with open(tmp, "x") as f:
        f.write(text)
        f.flush()
        os.fsync(f.fileno())
    try:
        os.link(tmp, path)
    finally:
        os.unlink(tmp)
    fsync_dir(os.path.dirname(path))


def fsync_dir(path: str) -> None:
    fd = os.open(path, os.O_RDONLY | os.O_DIRECTORY)
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


class JsonlLog:
    """Append-only JSON lines; each record flushed and (by default) fsynced."""

    def __init__(self, path: str, sync: bool = True):
        self.f = open(path, "a")
        self.sync = sync

    def put(self, rec: dict, sync: bool | None = None) -> dict:
        self.f.write(json.dumps(rec, sort_keys=True) + "\n")
        self.f.flush()
        if self.sync if sync is None else sync:
            os.fsync(self.f.fileno())
        return rec

    def close(self) -> None:
        self.f.close()


def read_jsonl(path: str) -> list[dict]:
    if not os.path.exists(path):
        return []
    with open(path) as f:
        return oclog.read_jsonl(f)[0]


def parse_env(path: str) -> dict[str, str]:
    """KEY=value lines (the launcher's format); comments and blanks ignored."""
    env = {}
    with open(path) as f:
        for n, line in enumerate(f, 1):
            line = line.strip()
            if not line or line.startswith("#"):
                continue
            k, sep, v = line.partition("=")
            if not sep or not k.isidentifier() or any(c in v for c in " \t\"'`$;&|<>"):
                raise ValueError(f"{path}:{n}: expected KEY=value without spaces, quotes or shell syntax")
            env[k] = v
    return env


def read_buildinfo(path: str) -> dict[str, str] | None:
    if not os.path.exists(path):
        return None
    out = {}
    with open(path) as f:
        for line in f:
            k, sep, v = line.rstrip("\n").partition("=")
            if sep:
                out[k] = v
    return out


def build_problems(exe: str, info: dict | None, repo: str = REPO) -> list[str]:
    """Why this binary is not an identified clean build (empty = identified)."""
    if info is None:
        return ["BUILDINFO missing (build with `make release`)"]
    p = []
    if info.get("format") != "openchair-buildinfo-1":
        p.append("BUILDINFO format unknown")
    if info.get("binary_sha256") != sha256_file(exe):
        p.append("binary does not match BUILDINFO (stale BUILDINFO or rebuilt binary)")
    if info.get("dirty") != "0":
        p.append("BUILDINFO marks a dirty or changing source tree")
    try:
        head = subprocess.run(["git", "-C", repo, "rev-parse", "HEAD"], capture_output=True, text=True,
                              check=True).stdout.strip()
        if head != info.get("commit"):
            p.append(f"source checkout is at {head[:12]}, BUILDINFO commit is {str(info.get('commit'))[:12]}")
        mod = subprocess.run(["git", "-C", repo, "status", "--porcelain", "--untracked-files=no"],
                             capture_output=True, text=True, check=True).stdout.splitlines()
        mod = [x[3:] for x in mod if x.strip()]
        if mod:
            p.append("checkout has modified tracked files (launcher, tools or sources differ from the "
                     f"commit): {', '.join(mod[:5])}")
    except (OSError, subprocess.CalledProcessError):
        p.append("source commit not verifiable (no git checkout)")
    return p


def host_facts() -> dict:
    facts = {"node": platform.node(), "kernel": platform.release(), "machine": platform.machine(),
             "python": platform.python_version(), "pidfd": ocinject.PidfdOps().available()}
    for key, path in (("model", "/proc/device-tree/model"), ("os_release", "/etc/os-release")):
        try:
            with open(path, errors="replace") as f:
                text = f.read().replace("\0", "").strip()
            if key == "os_release":
                text = next((ln.split("=", 1)[1].strip('"') for ln in text.splitlines()
                             if ln.startswith("PRETTY_NAME=")), text[:200])
            facts[key] = text
        except OSError:
            facts[key] = None
    try:
        facts["net"] = sorted(os.listdir("/sys/class/net"))
        up = []
        for n in facts["net"]:
            with open(f"/sys/class/net/{n}/operstate") as f:
                if f.read().strip() == "up":
                    up.append(n)
        facts["net_up"] = up                          # recorded; offline operation is checked separately
    except OSError:
        facts["net"] = facts["net_up"] = None
    return facts


def free_bytes(path: str) -> int:
    st = os.statvfs(path)
    return st.f_bavail * st.f_frsize


def existing_ancestor(path: str) -> str:
    while not os.path.exists(path):
        path = os.path.dirname(path.rstrip("/")) or "/"
    return path


def tree_bytes(path: str, seen: set | None = None) -> int:
    """Allocated-size estimate (st_size) of regular files; each inode once."""
    seen = set() if seen is None else seen
    total = 0
    for root, _dirs, files in os.walk(path):
        for name in files:
            try:
                st = os.lstat(os.path.join(root, name))
            except OSError:
                continue
            if (st.st_dev, st.st_ino) not in seen:
                seen.add((st.st_dev, st.st_ino))
                total += st.st_size
    return total


def take_lock(path: str) -> int | None:
    """Exclusive non-blocking flock; the fd (kept open) or None if held elsewhere."""
    fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_CLOEXEC, 0o600)
    try:
        fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except BlockingIOError:
        os.close(fd)
        return None
    return fd


def proc_identity(pid: int) -> tuple[int, str] | None:
    st = ocmon.read_stat(pid)
    if st is None or st["state"] in ("Z", "X"):
        return None
    try:
        with open(f"/proc/{pid}/cmdline", "rb") as f:
            argv = f.read().split(b"\0")
    except OSError:
        return None
    return st["starttime"], " ".join(a.decode(errors="replace") for a in argv if a)


def alive_same(pid: int, starttime: int) -> bool:
    ident = proc_identity(pid)
    return ident is not None and ident[0] == starttime


def signal_verified(pid: int, starttime: int, sig: int) -> str:
    """Signals the supervisor through a pidfd after re-checking its identity."""
    ops = ocinject.PidfdOps()
    if not ops.available():
        return "pidfd unavailable (fail closed)"
    try:
        fd = ops.open(pid)
    except OSError as e:
        return f"pidfd_open: {e.errno}"
    try:
        if not alive_same(pid, starttime):
            return "identity changed"
        ops.send(fd, sig)
        return "ok"
    except OSError as e:
        return f"pidfd_send_signal: {e.errno}"
    finally:
        ops.close(fd)


def disk_record_due(decision: str, last: str | None, t: float, last_put_t: float | None) -> bool:
    """A DISK record when the decision changes and at least every RUNNER_HB_S (pure; tested)."""
    return decision != last or last_put_t is None or t - last_put_t >= RUNNER_HB_S


def disk_decision(free: int, reserve: int, remaining_s: float, rate_bph: float, expected_bph: float) -> str:
    """ok | warn_projection | warn_rate | guard (pure; tested)."""
    if free < reserve:
        return "guard"
    if free < reserve + 2.0 * max(rate_bph, expected_bph) * remaining_s / H:
        return "warn_projection"
    if expected_bph > 0 and rate_bph > 10.0 * expected_bph:
        return "warn_rate"
    return "ok"


# ---------------------------------------------------------------- collector

class FlogCollector:
    """Hard-links every fallback-log inode in `logdir` into `dest` (see module doc)."""

    def __init__(self, logdir: str, dest: str, out: JsonlLog | None):
        self.logdir, self.dest, self.out = logdir, dest, out
        self.inodes: dict[int, str] = {}
        self.offsets: dict[str, int] = {}             # link name -> bytes already parsed
        for name in sorted(os.listdir(dest)):          # resume: links made by an earlier runner
            if name.startswith(".tmp-"):              # interrupted collection: adopted below
                continue
            try:
                self.inodes[os.lstat(os.path.join(dest, name)).st_ino] = name
            except OSError:
                pass
        for name in sorted(os.listdir(dest)):          # a runner died between link and rename: the
            if name.startswith(".tmp-"):              # tmp may be the only link left to its inode
                self._adopt(os.path.join(dest, name), name[5:])
                fsync_dir(dest)

    def _adopt(self, tmp: str, name: str) -> bool:
        """Gives a linked inode its final name; drops it if already kept. True if new."""
        ino = os.lstat(tmp).st_ino
        if ino in self.inodes:
            os.unlink(tmp)
            return False
        final = f"{len(self.inodes) + 1:04d}-ino{ino}"
        os.rename(tmp, os.path.join(self.dest, final))
        self.inodes[ino] = final
        if self.out:
            self.out.put({"type": "FLOG_LINKED", "mono_ns": mono_ns(), "name": name, "inode": ino,
                          "link": final}, sync=False)
        return True

    def same_filesystem(self) -> bool:
        return os.stat(self.logdir).st_dev == os.stat(self.dest).st_dev

    def collect(self) -> int:
        """One pass; returns the number of new inodes linked."""
        new = 0
        for name in FLOG_NAMES:
            src = os.path.join(self.logdir, name)
            tmp = os.path.join(self.dest, f".tmp-{name}")
            try:
                os.link(src, tmp)                     # links whatever inode holds the name now
            except FileNotFoundError:
                continue
            except FileExistsError:                   # cannot happen after __init__'s adoption; never
                new += self._adopt(tmp, name)         # unlink it blindly: it may be the only link
                continue
            except OSError as e:
                if self.out:
                    self.out.put({"type": "COLLECT_ERROR", "mono_ns": mono_ns(), "name": name, "errno": e.errno})
                continue
            new += self._adopt(tmp, name)
        if new:
            fsync_dir(self.dest)
        return new

    def new_events(self) -> list:
        """Events from complete lines appended since the last call (each line is
        written once, to one inode, so reading every linked inode from its own
        offset sees each line once). Cheap: only new bytes are parsed."""
        out = []
        for name in sorted(self.inodes.values()):
            path = os.path.join(self.dest, name)
            off = self.offsets.get(name, 0)
            try:
                with open(path, "rb") as f:
                    f.seek(off)
                    data = f.read()
            except OSError:
                continue
            end = data.rfind(b"\n") + 1
            if end == 0:
                continue
            self.offsets[name] = off + end
            for line in data[:end].decode(errors="replace").splitlines():
                e = oclog.parse_flog_line(line)
                if e is not None:
                    out.append(e)
        return out


# -------------------------------------------------------------- run state

@dataclasses.dataclass
class Fault:
    fid: str
    comp: str
    kind: str
    offset_s: float
    state: str = "PENDING"            # PENDING | ATTEMPTED | DELIVERED | FAILED | SKIPPED
    postponed: bool = False


def fault_states(schedule: list, records: list[dict]) -> list[Fault]:
    """Schedule state from raw/injections.jsonl: an ATTEMPT is never repeated."""
    faults = [Fault(*e) for e in schedule]
    by_id = {f.fid: f for f in faults}
    for r in records:
        f = by_id.get(r.get("id"))
        if f is None:
            continue
        t = r.get("type")
        if t == "ATTEMPT" and f.state == "PENDING":
            f.state = "ATTEMPTED"
        elif t == "injection":
            f.state = "DELIVERED" if r.get("ok") else "FAILED"
        elif t == "SKIPPED":
            f.state = "SKIPPED"
        elif t == "POSTPONED":
            f.postponed = True
    return faults


class Runner:
    def __init__(self, run: str, meta: dict):
        self.run, self.meta = run, meta
        self.raw = os.path.join(run, "raw")
        self.ev = JsonlLog(os.path.join(self.raw, "runner.jsonl"))
        self.inj = JsonlLog(os.path.join(self.raw, "injections.jsonl"))
        self.mon = JsonlLog(os.path.join(self.raw, "monitor.jsonl"), sync=False)
        self.collector = FlogCollector(os.path.join(run, "app-log"), os.path.join(self.raw, "flog"), self.ev)
        self.proc: subprocess.Popen | None = None
        self.pid = self.starttime = None
        self.startup_mono = None
        self.gen = 0
        self.stop_reason = None
        self.stop_sent_t: float | None = None        # time.monotonic() of the first DELIVERED STOP SIGTERM
        self.stop_recorded = False                    # the STOP record is written once per run
        self.errors = 0                               # RUNNER_ERROR count of this generation
        self.disk_hist: list[tuple[int, int]] = []
        self.recent: list = []                        # fallback-log events of the last settle window
        self.last_state = None                        # latest SYSTEM_STATE event

    def absorb(self) -> list:
        new = self.collector.new_events()
        for e in new:
            if e.ev == "SYSTEM_STATE":
                self.last_state = e
        self.recent.extend(e for e in new if e.ev in ("DEGRADED", "CHILD_EXIT", "SPAWN"))
        horizon = mono_ns() - int(self.meta["settle_s"] * 1e9) - int(60e9)
        self.recent = [e for e in self.recent if e.mono_ns is None or e.mono_ns >= horizon]
        return new

    # -- records
    def put(self, typ: str, **kv) -> dict:
        return self.ev.put({"type": typ, "run_id": self.meta["run_id"], "mono_ns": mono_ns(),
                            "wall": time.time(), "boot_id": boot_id(), "gen": self.gen, **kv})

    # -- launch
    def launch(self) -> int:
        env_path = os.path.join(self.run, "meta", "openchair.env")
        flags = os.O_WRONLY | os.O_APPEND | os.O_CREAT | os.O_CLOEXEC
        out = os.open(os.path.join(self.raw, "supervisor.stdout"), flags, 0o600)
        err = os.open(os.path.join(self.raw, "supervisor.stderr"), flags, 0o600)
        try:
            self.proc = subprocess.Popen([LAUNCHER, env_path], stdin=subprocess.DEVNULL, stdout=out, stderr=err,
                                         start_new_session=True, close_fds=True)
        finally:
            os.close(out)
            os.close(err)
        t_end = time.monotonic() + 10.0
        while time.monotonic() < t_end:
            rc = self.proc.poll()
            if rc is not None:
                self.put("LAUNCH_FAILED", exit=rc, locked=rc == LOCKED_EXIT)
                return LOCKED_EXIT if rc == LOCKED_EXIT else 3
            ident = proc_identity(self.proc.pid)
            if ident and "--role supervisor" in ident[1]:
                self.pid, (self.starttime, cmdline) = self.proc.pid, ident
                if "--lifetime-ms" in cmdline:
                    self.put("LAUNCH_REFUSED", reason="--lifetime-ms present", cmdline=cmdline)
                    self.signal(signal.SIGTERM, "launch refused")
                    return 3
                self.put("LAUNCH", pid=self.pid, starttime=self.starttime, cmdline=cmdline)
                return 0
            time.sleep(0.05)
        self.put("LAUNCH_FAILED", reason="supervisor did not appear within 10 s")
        return 3

    def signal(self, sig: int, why: str) -> str:
        res = signal_verified(self.pid, self.starttime, sig)
        self.put("SIGNAL_SENT", signal=signal.Signals(sig).name, why=why, result=res)
        return res

    # -- attach / monitor
    def attach_header(self) -> None:
        self.mon.put({"type": "header", "tool": "ocsoak", "run_id": self.meta["run_id"], "gen": self.gen,
                      "boot_id": boot_id(), "clk_tck": ocmon.CLK_TCK, "root_pid": self.pid,
                      "root_starttime": self.starttime, "interval_s": self.meta["monitor_interval_s"],
                      "start_mono_ns": mono_ns()}, sync=True)

    def monitor_round(self) -> bool:
        recs, _ = ocmon.sample(self.pid)
        recs = [r for r in recs if not (r["pid"] == self.pid and r["starttime"] != self.starttime)]
        for r in recs:
            r["gen"] = self.gen
            self.mon.put(r, sync=False)
        return any(r["pid"] == self.pid for r in recs)

    # -- startup
    def wait_startup(self) -> bool:
        t_end = time.monotonic() + STARTUP_TIMEOUT_S
        while time.monotonic() < t_end:
            self.collector.collect()
            for e in self.absorb():
                if e.ev == "STARTUP_COMPLETE" and e.pid == self.pid and e.mono_ns:
                    self.startup_mono = e.mono_ns
                    self.put("STARTUP", flog_mono_ns=e.mono_ns, sess=e.sess, seq=e.seq, origin=e.origin)
                    return True
            if not alive_same(self.pid, self.starttime):
                break
            time.sleep(0.2)
        self.put("STARTUP_MISSING")
        return False

    # -- faults
    def system_ready(self, settle_ns: int) -> bool:
        """The latest SYSTEM_STATE shows every readiness token of the workload (service=ok:
        processes, pipelines, reader hardware health and storage; plus the valid measurements
        the workload guarantees) and nothing degraded, exited or respawned within the settle
        window. `complete` is not required: it needs a valid distance measurement, which a
        healthy no-target device never has."""
        if self.last_state is None or not state_has(self.last_state.msg, workload_of(self.meta)["ready"]):
            return False
        now = mono_ns()
        return not any(e.mono_ns and now - e.mono_ns < settle_ns for e in self.recent)

    def run_faults(self, faults: list[Fault]) -> None:
        now = mono_ns()
        settle = int(self.meta["settle_s"] * 1e9)
        for f in faults:
            if f.state != "PENDING":
                continue
            due = self.startup_mono + int(f.offset_s * 1e9)
            if now < due:
                return                                 # faults run in schedule order
            if not self.system_ready(settle):
                if now - due > int(self.meta["max_postpone_s"] * 1e9):
                    self.inj.put({"type": "SKIPPED", "id": f.fid, "comp": f.comp, "kind": f.kind,
                                  "mono_ns": now, "reason": "system not ready within max postpone"})
                    f.state = "SKIPPED"
                    continue
                if not f.postponed:
                    self.inj.put({"type": "POSTPONED", "id": f.fid, "comp": f.comp, "kind": f.kind,
                                  "mono_ns": now, "reason": "system not ready (workload readiness not shown, "
                                                            "or settling)"})
                    f.postponed = True
                return
            self.inj.put({"type": "ATTEMPT", "id": f.fid, "comp": f.comp, "kind": f.kind, "mono_ns": mono_ns(),
                          "due_mono_ns": due})
            f.state = "ATTEMPTED"
            rec = ocinject.inject(self.pid, f.comp, f.kind, f.fid, self.meta["origin"], self.inj.f,
                                  root_starttime=self.starttime)
            os.fsync(self.inj.f.fileno())
            f.state = "DELIVERED" if rec.get("ok") else "FAILED"
            return                                     # one fault per tick

    # -- disk
    def disk_check(self, remaining_s: float) -> tuple[str, dict]:
        seen: set = set()
        used = tree_bytes(self.run, seen) + tree_bytes(self.meta["store_dir"], seen)   # incl. linked logs once
        now = mono_ns()
        self.disk_hist.append((now, used))
        self.disk_hist = [(t, b) for t, b in self.disk_hist if now - t <= int(H * 1e9)]
        t0, b0 = self.disk_hist[0]
        rate = (used - b0) * H * 1e9 / (now - t0) if now - t0 > int(60e9) else 0.0
        free = min(free_bytes(self.run), free_bytes(existing_ancestor(self.meta["store_dir"])))
        d = disk_decision(free, self.meta["reserve_bytes"], remaining_s, rate, self.meta["expected_bytes_per_hour"])
        return d, {"free": free, "used": used, "rate_bph": round(rate, 1), "decision": d}

    # -- main loop
    def error(self, where: str, e: BaseException) -> None:
        """Records a failed tick (best effort: the record itself may hit the same
        failure, e.g. ENOSPC). The loop goes on, so the planned stop still happens."""
        self.errors += 1
        if self.errors > ERROR_LOG_MAX:
            return
        try:
            self.put("RUNNER_ERROR", where=where, error=f"{type(e).__name__}: {e}",
                     errno=getattr(e, "errno", None), count=self.errors)
        except Exception as e2:                        # noqa: BLE001 - nothing else can record it
            print(f"ocsoak: RUNNER_ERROR in {where}: {e!r}; recording failed: {e2!r}", file=sys.stderr)

    def loop(self, faults: list[Fault]) -> None:
        st = {"nxt": {"collect": 0.0, "mon": 0.0, "disk": 0.0, "hb": time.monotonic() + RUNNER_HB_S},
              "stop_at": self.startup_mono + int(self.meta["planned_duration_s"] * 1e9),
              "last_disk": None, "forced": False, "next_stop_try": 0.0}
        while True:
            try:
                if self.tick(faults, st):
                    break
            except Exception as e:                     # noqa: BLE001 - one bad tick must not end the soak
                self.error("loop", e)
            time.sleep(0.2)

    def send_stop(self, st: dict) -> None:
        """Records STOP once, then sends SIGTERM until it is delivered (retried every
        STOP_RETRY_S); only a delivered signal counts as sent."""
        if not self.stop_recorded:
            self.put("STOP", reason=self.stop_reason)
            self.stop_recorded = True
        if time.monotonic() < st["next_stop_try"]:
            return
        st["next_stop_try"] = time.monotonic() + STOP_RETRY_S
        if self.signal(signal.SIGTERM, self.stop_reason) == "ok":
            self.stop_sent_t = time.monotonic()

    def tick(self, faults: list[Fault], st: dict) -> bool:
        """One pass of the main loop; True when the supervisor is gone. Each step is
        guarded on its own, so a failing step (collection, monitor, disk, records)
        never blocks the others, in particular the planned stop."""
        nxt, stop_at = st["nxt"], st["stop_at"]
        t = time.monotonic()
        if t >= nxt["collect"]:
            nxt["collect"] = t + COLLECT_S
            with self.guard("collect"):
                self.collector.collect()
                self.absorb()
            if self.stop_sent_t is None and not self.stop_reason:
                with self.guard("faults"):
                    self.run_faults(faults)
        if t >= nxt["mon"]:
            nxt["mon"] = t + self.meta["monitor_interval_s"]
            with self.guard("monitor"):
                if not self.monitor_round() and not alive_same(self.pid, self.starttime):
                    return True
        if t >= nxt["disk"]:
            nxt["disk"] = t + DISK_S
            with self.guard("disk"):                   # unmeasurable: recorded, retried next check
                d, info = self.disk_check(max(0.0, (stop_at - mono_ns()) / 1e9))
                if d == "guard" and self.stop_sent_t is None:
                    self.stop_reason = "DISK_GUARD"
                if disk_record_due(d, st["last_disk"], t, st.get("disk_put_t")):
                    st["last_disk"], st["disk_put_t"] = d, t
                    self.put("DISK", **info)
        if t >= nxt["hb"]:
            nxt["hb"] = t + RUNNER_HB_S
            with self.guard("heartbeat"):
                os.fsync(self.mon.f.fileno())
                self.put("RUNNER_HB", pending=[f.fid for f in faults if f.state == "PENDING"], errors=self.errors)
        if self.stop_sent_t is None and (mono_ns() >= stop_at or self.stop_reason):
            self.stop_reason = self.stop_reason or "PLANNED"
            with self.guard("stop"):
                self.send_stop(st)
        if self.stop_sent_t is not None and not st["forced"] and time.monotonic() - self.stop_sent_t > STOP_TIMEOUT_S:
            st["forced"] = True                        # once: the supervisor's own forced stop
            with self.guard("stop"):
                self.put("STOP_TIMEOUT")
                self.signal(signal.SIGTERM, "second SIGTERM (supervisor force stop)")
        return self.proc is not None and self.proc.poll() is not None

    @contextlib.contextmanager
    def guard(self, where: str):
        try:
            yield
        except Exception as e:                         # noqa: BLE001 - recorded; the soak goes on
            self.error(where, e)

    def finish(self) -> None:
        if self.proc is not None:
            rc = self.proc.wait()
            self.put("SUPERVISOR_EXIT", source="waitpid", returncode=rc)
        else:
            while alive_same(self.pid, self.starttime):
                time.sleep(0.2)
            self.put("SUPERVISOR_EXIT", source="unavailable", returncode=None,
                     note="resumed runner is not the parent; the exit status cannot be observed")
        finalize(self)


def finalize(r: Runner) -> None:
    for _ in range(3):                                 # the log is closed once the supervisor is gone
        r.collector.collect()
    seen: set = set()                                  # final consumption: the measured rate for the next plan
    r.put("DISK_FINAL", used=tree_bytes(r.run, seen) + tree_bytes(r.meta["store_dir"], seen),
          free=free_bytes(r.run))
    exe = r.meta["exe"]
    end_sha = sha256_file(exe) if os.path.exists(exe) else None
    r.put("FINALIZED", binary_sha256_end=end_sha, flog_inodes=len(r.collector.inodes))
    os.fsync(r.mon.f.fileno())
    for log in (r.ev, r.inj, r.mon):
        log.close()
    write_sums(r.run)


def write_sums(run: str) -> None:
    lines = []
    for top in ("meta", "raw", "app-log"):
        for root, _dirs, files in os.walk(os.path.join(run, top)):
            for name in sorted(files):
                p = os.path.join(root, name)
                lines.append(f"{sha256_file(p)}  {os.path.relpath(p, run)}\n")
    write_once(os.path.join(run, "SHA256SUMS"), "".join(sorted(lines, key=lambda x: x[66:])))


# --------------------------------------------------------------- commands

def parse_schedule(text: str) -> list[tuple]:
    out = []
    for k, item in enumerate(text.split(","), 1):
        comp, kind, off = item.split(":")
        if comp not in ("light", "distance", "hub") or kind not in ("crash", "hang"):
            raise ValueError(f"bad schedule entry {item}")
        out.append((f"f{k}", comp, kind, float(off)))
    return out


def plan(a) -> dict:
    """Validated run plan; raises ValueError with the reason a run is refused."""
    graded = a.mode == "graded"
    if not ocinject.PidfdOps().available():
        raise ValueError("pidfd signalling is unavailable on this host: faults and the stop could not be "
                         "delivered safely (fail closed)")
    env = parse_env(a.env)
    for k in ("OC_EXE", "OC_RUNTIME_DIR", "OC_STORE_DIR", "OC_LOCK"):
        if not env.get(k, "").startswith("/"):
            raise ValueError(f"{k} must be an absolute path in {a.env}")
    if env.get("OC_INPUT") not in ("live", "sim"):
        raise ValueError(f"OC_INPUT must be live or sim in {a.env}")
    if "OC_LIFETIME_MS" in env:
        raise ValueError("OC_LIFETIME_MS must not be set (the soak stops the supervisor with SIGTERM)")
    if int(env.get("OC_CHILD_STAT_MS", "60000")) < 100:
        raise ValueError("OC_CHILD_STAT_MS must be 100..60000 for a soak (nonzero reporting)")
    if int(env.get("OC_HB_LOG_MS", "60000")) > 3600000:
        raise ValueError("OC_HB_LOG_MS above one hour cannot show hourly heartbeats")
    if graded:
        if env["OC_INPUT"] != "live":
            raise ValueError("a graded run requires OC_INPUT=live (SIMULATED runs are rehearsals)")
        if a.duration_s is not None or a.schedule is not None or a.min_duration_s is not None:
            raise ValueError("a graded run uses the fixed 48 h 30 min plan and default fault schedule")
        if a.expected_bytes_per_hour is None:
            raise ValueError("a graded run needs --expected-bytes-per-hour measured in a rehearsal")
        if getattr(a, "expected_rate_basis", None) not in ("measured", "upper-bound"):
            raise ValueError("a graded run needs --expected-rate-basis measured|upper-bound (how the "
                             "--expected-bytes-per-hour value was obtained; an estimate is never a measurement)")
        if env.get("OC_UI") not in PHYSICAL_UI_MODES and not a.headless_approved:
            raise ValueError("a graded run uses the integrated physical UI (OC_UI=pitft or pitft3; cli/cli3 "
                             "are not the physical UI); a headless graded run needs --headless-approved "
                             "(an approved, documented deviation)")
        if env.get("OC_UI") in PHYSICAL_UI_MODES and (not env.get("OC_UI_FB") or not env.get("OC_UI_GPIO")):
            raise ValueError("OC_UI=pitft|pitft3 needs OC_UI_FB and OC_UI_GPIO")
        if a.workload not in (None, GRADED_WORKLOAD):
            raise ValueError(f"a graded run uses the {GRADED_WORKLOAD} workload (valid-measurement recovery of "
                             "both readers is required)")
    planned = GRADED_PLANNED_S if graded else (a.duration_s or REHEARSAL_PLANNED_S)
    schedule = list(GRADED_SCHEDULE) if graded else (parse_schedule(a.schedule) if a.schedule
                                                     else list(REHEARSAL_SCHEDULE))
    if any(off >= planned for *_x, off in schedule):
        raise ValueError("every fault must be scheduled before the planned stop")
    workload = a.workload or GRADED_WORKLOAD
    if workload not in WORKLOADS:
        raise ValueError(f"unknown workload {workload!r} (one of {', '.join(WORKLOADS)})")
    return {"env": env, "graded": graded, "planned": planned, "schedule": schedule,
            "min_duration_s": GRADED_MIN_S if graded else (a.min_duration_s or planned), "workload": workload}


def cmd_start(a) -> int:
    try:
        p = plan(a)
    except (ValueError, OSError) as e:
        print(f"ocsoak: refused: {e}", file=sys.stderr)
        return 2
    env = p["env"]
    exe = env["OC_EXE"]
    info = read_buildinfo(a.buildinfo or os.path.join(os.path.dirname(exe), "BUILDINFO"))
    problems = build_problems(exe, info)
    if p["graded"] and problems:
        print("ocsoak: refused: build not identified: " + "; ".join(problems), file=sys.stderr)
        return 2
    run = os.path.abspath(a.run_dir)
    os.makedirs(run, exist_ok=False)
    for d in ("meta", "raw", "raw/flog", "app-log"):
        os.makedirs(os.path.join(run, d), mode=0o700)
    lock = take_lock(os.path.join(run, "runner.lock"))
    assert lock is not None                            # fresh directory
    expected = a.expected_bytes_per_hour or 8 * MIB
    reserve = a.reserve_bytes
    free = min(free_bytes(run), free_bytes(existing_ancestor(env["OC_STORE_DIR"])))
    need = reserve + 2 * expected * p["planned"] / H
    collector_same_fs = os.stat(os.path.join(run, "app-log")).st_dev == os.stat(os.path.join(run, "raw/flog")).st_dev
    eff = dict(env, OC_LOG_DIR=os.path.join(run, "app-log"))
    meta = {
        "format": "ocsoak-run-1", "run_id": uuid.uuid4().hex, "mode": a.mode, "graded": p["graded"],
        "input": env["OC_INPUT"], "origin": "LIVE" if env["OC_INPUT"] == "live" else "SIMULATED",
        "planned_duration_s": p["planned"], "min_duration_s": p["min_duration_s"],
        "schedule": p["schedule"], "settle_s": a.settle_s, "max_postpone_s": a.max_postpone_s,
        "workload": p["workload"],
        "monitor_interval_s": a.monitor_interval_s, "hb_log_ms": int(env.get("OC_HB_LOG_MS", "60000")),
        "ui": env.get("OC_UI"), "ui_fb": env.get("OC_UI_FB"), "ui_gpio": env.get("OC_UI_GPIO"),
        "headless_approved": bool(a.headless_approved),
        "exe": exe, "exe_sha256": sha256_file(exe), "launcher": LAUNCHER, "launcher_sha256": sha256_file(LAUNCHER),
        "env_source": os.path.abspath(a.env), "env_source_sha256": sha256_file(a.env),
        "store_dir": env["OC_STORE_DIR"], "lock": env["OC_LOCK"],
        "buildinfo": info, "build_problems": problems,
        "boot_id": boot_id(), "start_mono_ns": mono_ns(), "start_wall": time.time(),
        "host": host_facts(), "disk": {"free_at_start": free, "needed_at_start": int(need)},
        "expected_bytes_per_hour": expected,
        "expected_rate_measured": a.expected_bytes_per_hour is not None
                                  and getattr(a, "expected_rate_basis", None) == "measured",
        "expected_rate_basis": getattr(a, "expected_rate_basis", None)
                               or ("unspecified" if a.expected_bytes_per_hour is not None else "placeholder"),
        "reserve_bytes": reserve, "collector_same_filesystem": collector_same_fs,
    }
    if not collector_same_fs:
        print("ocsoak: refused: fallback-log links need app-log and raw/flog on one filesystem", file=sys.stderr)
        return 2
    write_once(os.path.join(run, "meta", "openchair.env"), "".join(f"{k}={v}\n" for k, v in eff.items()))
    if info is not None:
        shutil.copyfile(a.buildinfo or os.path.join(os.path.dirname(exe), "BUILDINFO"),
                        os.path.join(run, "meta", "BUILDINFO"))
    write_once(os.path.join(run, "meta", "run.json"), json.dumps(meta, indent=1, sort_keys=True) + "\n")
    r = Runner(run, meta)
    if free < need:
        r.put("DISK_REFUSED", free=free, needed=int(need))
        if p["graded"]:
            print(f"ocsoak: refused: {free} bytes free, {int(need)} needed", file=sys.stderr)
            finalize(r)
            return 2
    rc = r.launch()
    if rc != 0:
        finalize(r)
        print(f"ocsoak: launch failed ({'instance lock held' if rc == LOCKED_EXIT else 'see raw/runner.jsonl'})",
              file=sys.stderr)
        return rc
    r.attach_header()
    if not r.wait_startup():
        r.signal(signal.SIGTERM, "no STARTUP_COMPLETE")
        r.finish()
        return 3
    print(f"ocsoak: run {meta['run_id']} started; supervisor pid {r.pid}; planned stop "
          f"{p['planned'] / H:.2f} h after STARTUP_COMPLETE", file=sys.stderr, flush=True)
    r.loop(fault_states(p["schedule"], []))
    r.finish()
    os.close(lock)
    return 0


def load_run(run: str) -> tuple[dict, list[dict]]:
    with open(os.path.join(run, "meta", "run.json")) as f:
        meta = json.load(f)
    return meta, read_jsonl(os.path.join(run, "raw", "runner.jsonl"))


def stop_delivered(recs: list[dict]) -> bool:
    """Whether a STOP SIGTERM (not a launch refusal) was delivered (result ok)."""
    stop = next((x for x in recs if x.get("type") == "STOP"), None)
    return stop is not None and any(x.get("type") == "SIGNAL_SENT" and x.get("result") == "ok"
                                    and x.get("why") == stop.get("reason") for x in recs)


def cmd_resume(a) -> int:
    run = os.path.abspath(a.run)
    lock = take_lock(os.path.join(run, "runner.lock"))
    if lock is None:
        print("ocsoak: refused: another runner holds this run", file=sys.stderr)
        return 75
    meta, recs = load_run(run)
    if any(r["type"] == "FINALIZED" for r in recs) or os.path.exists(os.path.join(run, "SHA256SUMS")):
        print("ocsoak: refused: run already finalized", file=sys.stderr)
        return 2
    launch = next((r for r in recs if r["type"] == "LAUNCH"), None)
    startup = next((r for r in recs if r["type"] == "STARTUP"), None)
    r = Runner(run, meta)
    r.gen = 1 + max((x.get("gen", 0) for x in recs), default=0)
    if launch is None or startup is None:
        r.put("DISCONTINUITY", reason="no launch/startup record; nothing to resume")
        finalize(r)
        return 2
    r.pid, r.starttime, r.startup_mono = launch["pid"], launch["starttime"], startup["flog_mono_ns"]
    if boot_id() != meta["boot_id"]:
        r.put("DISCONTINUITY", reason="boot ID changed (reboot): CLOCK_MONOTONIC and the run are not continuous",
              old_boot_id=meta["boot_id"])
        finalize(r)
        return 2
    if not alive_same(r.pid, r.starttime):
        r.put("SUPERVISOR_EXIT", source="unavailable", returncode=None,
              note="supervisor already gone when the runner resumed")
        finalize(r)
        return 2
    last = max((x["mono_ns"] for x in recs if "mono_ns" in x), default=None)
    r.put("ATTACH", previous_gen=r.gen - 1, last_record_mono_ns=last, gap_s=None if last is None else
          round((mono_ns() - last) / 1e9, 3))
    r.attach_header()
    faults = fault_states(meta["schedule"], read_jsonl(os.path.join(run, "raw", "injections.jsonl")))
    for f in faults:
        if f.state == "ATTEMPTED":
            r.put("FAULT_OUTCOME_UNKNOWN", id=f.fid, note="ATTEMPT recorded without an outcome; not repeated")
    stop = next((x for x in recs if x["type"] == "STOP"), None)
    if stop is not None:
        r.stop_reason, r.stop_recorded = stop["reason"], True
        if stop_delivered(recs):                       # never a second SIGTERM by accident
            r.stop_sent_t = time.monotonic()
            r.put("STOP_ALREADY_SENT", reason=stop["reason"])
        else:                                          # recorded but never delivered: send it now
            r.put("STOP_NOT_DELIVERED", reason=stop["reason"])
    r.loop(faults)
    r.finish()
    os.close(lock)
    return 0


def cmd_stop(a) -> int:
    run = os.path.abspath(a.run)
    meta, recs = load_run(run)
    launch = next((x for x in recs if x["type"] == "LAUNCH"), None)
    if launch is None or not alive_same(launch["pid"], launch["starttime"]):
        print("ocsoak: no live supervisor for this run", file=sys.stderr)
        return 2
    with open(os.path.join(run, "raw", "runner.jsonl"), "a") as f:
        f.write(json.dumps({"type": "OPERATOR_STOP", "run_id": meta["run_id"], "mono_ns": mono_ns(),
                            "wall": time.time(), "boot_id": boot_id()}, sort_keys=True) + "\n")
        f.flush()
        os.fsync(f.fileno())
    res = signal_verified(launch["pid"], launch["starttime"], signal.SIGTERM)
    print(f"ocsoak: SIGTERM {res}; the active runner records the exit and finalizes", file=sys.stderr)
    return 0 if res == "ok" else 1


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    s = sub.add_parser("start")
    s.add_argument("--env", required=True)
    s.add_argument("--run-dir", required=True)
    m = s.add_mutually_exclusive_group(required=True)
    m.add_argument("--graded", dest="mode", action="store_const", const="graded")
    m.add_argument("--rehearsal", dest="mode", action="store_const", const="rehearsal")
    s.add_argument("--buildinfo", help="default: BUILDINFO next to OC_EXE")
    s.add_argument("--duration-s", type=float, help="rehearsal only (default 3600)")
    s.add_argument("--min-duration-s", type=float, help="rehearsal only (default: the planned duration)")
    s.add_argument("--schedule", help="rehearsal only: comp:kind:offset_s,...")
    s.add_argument("--expected-bytes-per-hour", type=float, help="measured rehearsal rate (graded: required)")
    s.add_argument("--expected-rate-basis", choices=("measured", "upper-bound"),
                   help="graded: required; 'upper-bound' records a conservative estimate, not a measurement")
    s.add_argument("--reserve-bytes", type=int, default=1 << 30)
    s.add_argument("--monitor-interval-s", type=float, default=10.0)
    s.add_argument("--settle-s", type=float, default=120.0)
    s.add_argument("--max-postpone-s", type=float, default=2 * H)
    s.add_argument("--headless-approved", action="store_true")
    s.add_argument("--workload", choices=sorted(WORKLOADS),
                   help=f"unattended workload (default and graded: {GRADED_WORKLOAD}); see WORKLOADS")
    s.set_defaults(fn=cmd_start)
    s = sub.add_parser("resume")
    s.add_argument("run")
    s.set_defaults(fn=cmd_resume)
    s = sub.add_parser("stop")
    s.add_argument("run")
    s.set_defaults(fn=cmd_stop)
    a = ap.parse_args(argv)
    signal.signal(signal.SIGHUP, signal.SIG_IGN)       # a closed terminal must not end the runner
    return a.fn(a)


if __name__ == "__main__":
    sys.exit(main())
