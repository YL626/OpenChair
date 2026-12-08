"""ocsoak building blocks: log collection under rotation, schedule state, build identity,
disk decisions, run-plan refusals, and the launcher / runner locks (real processes)."""
import argparse
import os
import signal
import subprocess
import sys
import tempfile
import time
import unittest

import ocsoak

MIB = 1 << 20


def line(seq, ev="X"):
    return (f"OCFL1 seq={seq} mono=1.{seq:09d} wall=1.000 sess=00000000000000aa ev={ev} comp=supervisor "
            f"inst=- pid=1 kind=SYSTEM origin=NONE inj=0 msg=x\n")


class Rotating:
    """Imitates oc_fallback_log rotation: .k -> .k+1 (onto the oldest discards it), active -> .1."""

    def __init__(self, d, files=4):
        self.d, self.files, self.seq = d, files, 0
        self.active = open(os.path.join(d, "fallback.log"), "a")

    def write(self, n=1):
        for _ in range(n):
            self.active.write(line(self.seq))
            self.seq += 1
        self.active.flush()

    def rotate(self):
        self.active.close()
        for k in range(self.files - 2, 0, -1):
            src = os.path.join(self.d, f"fallback.log.{k}")
            if os.path.exists(src):
                os.rename(src, os.path.join(self.d, f"fallback.log.{k + 1}"))
        os.rename(os.path.join(self.d, "fallback.log"), os.path.join(self.d, "fallback.log.1"))
        self.active = open(os.path.join(self.d, "fallback.log"), "a")


class Collector(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.logdir = os.path.join(self.tmp.name, "app-log")
        self.dest = os.path.join(self.tmp.name, "flog")
        os.makedirs(self.logdir)
        os.makedirs(self.dest)
        self.log = Rotating(self.logdir)
        self.c = ocsoak.FlogCollector(self.logdir, self.dest, None)

    def tearDown(self):
        self.log.active.close()
        self.tmp.cleanup()

    def all_seqs(self):
        out = []
        for name in sorted(os.listdir(self.dest)):
            with open(os.path.join(self.dest, name)) as f:
                out += [int(x.split()[1][4:]) for x in f]
        return sorted(out)

    def test_same_filesystem_and_unique_inodes(self):
        self.assertTrue(self.c.same_filesystem())
        self.log.write(3)
        self.assertEqual(self.c.collect(), 1)
        self.assertEqual(self.c.collect(), 0)                    # same inode: not linked twice
        self.log.rotate()
        self.log.write(2)
        self.assertEqual(self.c.collect(), 1)                    # only the new active inode
        self.assertEqual(len(os.listdir(self.dest)), 2)
        self.assertEqual(self.all_seqs(), list(range(5)))

    def test_link_keeps_discarded_inode(self):
        self.log.write(1)
        self.c.collect()
        for _ in range(4):                                       # first file is discarded by rotation
            self.log.rotate()
            self.log.write(1)
            self.c.collect()
        self.assertFalse(any(os.path.exists(os.path.join(self.logdir, f"fallback.log.{k}")) and
                             os.stat(os.path.join(self.logdir, f"fallback.log.{k}")).st_ino ==
                             os.stat(os.path.join(self.dest, sorted(os.listdir(self.dest))[0])).st_ino
                             for k in range(1, 4)))
        self.assertEqual(self.all_seqs(), list(range(5)))        # still preserved through the link

    def test_rotation_during_collection(self):
        self.log.write(2)
        real_link = os.link
        calls = []

        def racing_link(src, dst):
            real_link(src, dst)
            if not calls:                                         # rotate right after the first link
                self.log.rotate()
                self.log.write(2)
            calls.append(src)
        ocsoak.os.link = racing_link
        try:
            self.c.collect()
            self.c.collect()
        finally:
            ocsoak.os.link = real_link
        self.assertEqual(self.all_seqs(), list(range(4)))
        self.assertEqual(len(os.listdir(self.dest)), 2)          # no duplicate link of one inode
        self.assertFalse([n for n in os.listdir(self.dest) if n.startswith(".tmp")])

    def test_too_many_rotations_between_polls_lose_an_inode_detectably(self):
        """Periodic collection cannot guarantee capture: the loss shows as a sequence gap."""
        self.log.write(1)
        self.c.collect()
        for _ in range(5):
            self.log.rotate()
            self.log.write(1)
        self.c.collect()
        seqs = self.all_seqs()
        self.assertNotEqual(seqs, list(range(6)))
        import oclog
        lines = []
        for name in sorted(os.listdir(self.dest)):
            with open(os.path.join(self.dest, name)) as f:
                lines += f.readlines()
        self.assertTrue(oclog.read_flog(lines)[1].seq_gaps)

    def test_new_events_incremental_and_complete_lines_only(self):
        self.log.write(2)
        self.c.collect()
        self.assertEqual([e.seq for e in self.c.new_events()], [0, 1])
        self.log.active.write(line(2)[:20])                       # torn: not yet a line
        self.log.active.flush()
        self.assertEqual(self.c.new_events(), [])
        self.log.active.write(line(2)[20:])
        self.log.active.flush()
        self.log.seq = 3
        self.log.rotate()
        self.log.write(1)
        self.c.collect()
        self.assertEqual([e.seq for e in self.c.new_events()], [2, 3])

    def test_resume_knows_earlier_links(self):
        self.log.write(1)
        self.c.collect()
        c2 = ocsoak.FlogCollector(self.logdir, self.dest, None)
        self.assertEqual(c2.collect(), 0)


class Schedule(unittest.TestCase):
    SCHED = [("f1", "light", "crash", 10.0), ("f2", "distance", "crash", 20.0), ("f3", "hub", "crash", 30.0)]

    def test_attempt_is_never_repeated(self):
        recs = [{"type": "ATTEMPT", "id": "f1"}]                  # runner died before the outcome
        st = {f.fid: f.state for f in ocsoak.fault_states(self.SCHED, recs)}
        self.assertEqual(st, {"f1": "ATTEMPTED", "f2": "PENDING", "f3": "PENDING"})

    def test_outcomes_and_postponement(self):
        recs = [{"type": "ATTEMPT", "id": "f1"}, {"type": "injection", "id": "f1", "ok": True},
                {"type": "POSTPONED", "id": "f2"}, {"type": "ATTEMPT", "id": "f2"},
                {"type": "injection", "id": "f2", "ok": False}, {"type": "SKIPPED", "id": "f3"},
                {"type": "injection", "id": "zz", "ok": True}]
        fs = {f.fid: f for f in ocsoak.fault_states(self.SCHED, recs)}
        self.assertEqual((fs["f1"].state, fs["f2"].state, fs["f3"].state), ("DELIVERED", "FAILED", "SKIPPED"))
        self.assertTrue(fs["f2"].postponed)


class BuildIdentity(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.exe = os.path.join(self.tmp.name, "openchair")
        with open(self.exe, "wb") as f:
            f.write(b"binary")
        # a private clean checkout, so the result does not depend on this working tree's state
        self.repo = os.path.join(self.tmp.name, "repo")
        g = ["git", "-C", self.repo, "-c", "user.name=t", "-c", "user.email=t@example.invalid"]
        subprocess.run(["git", "init", "-q", self.repo], check=True)
        subprocess.run(g + ["commit", "-q", "--allow-empty", "-m", "c"], check=True)
        self.head = subprocess.run(["git", "-C", self.repo, "rev-parse", "HEAD"], capture_output=True,
                                   text=True, check=True).stdout.strip()

    def tearDown(self):
        self.tmp.cleanup()

    def info(self, **kw):
        d = {"format": "openchair-buildinfo-1", "commit": self.head, "dirty": "0",
             "binary_sha256": ocsoak.sha256_file(self.exe)}
        d.update(kw)
        return d

    def test_identified_build(self):
        self.assertEqual(ocsoak.build_problems(self.exe, self.info(), self.repo), [])

    def test_refusals(self):
        self.assertIn("BUILDINFO missing", ocsoak.build_problems(self.exe, None, self.repo)[0])
        self.assertTrue(any("does not match" in p for p in ocsoak.build_problems(self.exe, self.info(binary_sha256="0"), self.repo)))
        self.assertTrue(any("dirty" in p for p in ocsoak.build_problems(self.exe, self.info(dirty="1"), self.repo)))
        self.assertTrue(any("BUILDINFO commit" in p for p in ocsoak.build_problems(self.exe, self.info(commit="0" * 40), self.repo)))

    def test_rebuilt_binary_makes_buildinfo_stale(self):
        info = self.info()
        with open(self.exe, "ab") as f:
            f.write(b"rebuilt")
        self.assertTrue(any("does not match" in p for p in ocsoak.build_problems(self.exe, info, self.repo)))


class Disk(unittest.TestCase):
    def test_decisions(self):
        gib = 1 << 30
        self.assertEqual(ocsoak.disk_decision(10 * gib, gib, 3600, 0, 8 * MIB), "ok")
        self.assertEqual(ocsoak.disk_decision(gib - 1, gib, 3600, 0, 8 * MIB), "guard")
        self.assertEqual(ocsoak.disk_decision(gib + 100 * MIB, gib, 48 * 3600, 2 * MIB, 8 * MIB), "warn_projection")
        self.assertEqual(ocsoak.disk_decision(10 * gib, gib, 3600, 100 * MIB, 8 * MIB), "warn_rate")


def args(**kw):
    d = dict(mode="rehearsal", env=None, duration_s=None, schedule=None, min_duration_s=None,
             expected_bytes_per_hour=None, headless_approved=False, workload=None, expected_rate_basis="measured")
    d.update(kw)
    return argparse.Namespace(**d)


class Plan(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()

    def tearDown(self):
        self.tmp.cleanup()

    def env(self, **kw):
        base = {"OC_EXE": "/x/openchair", "OC_INPUT": "live", "OC_RUNTIME_DIR": "/x/run", "OC_LOG_DIR": "/x/log",
                "OC_STORE_DIR": "/x/store", "OC_LOCK": "/x/lock", "OC_UI": "pitft3",
                "OC_UI_FB": "/dev/fb1", "OC_UI_GPIO": "/dev/gpiochip0:UP=1,DOWN=2,ENTER=3:active-low:pull-up"}
        base.update(kw)
        p = os.path.join(self.tmp.name, "env")
        with open(p, "w") as f:
            f.writelines(f"{k}={v}\n" for k, v in base.items() if v is not None)
        return p

    def refused(self, a, text):
        with self.assertRaises(ValueError) as cm:
            ocsoak.plan(a)
        self.assertIn(text, str(cm.exception))

    def test_graded_plan_is_fixed(self):
        p = ocsoak.plan(args(mode="graded", env=self.env(), expected_bytes_per_hour=1e6))
        self.assertEqual((p["planned"], p["min_duration_s"]), (48.5 * 3600, 48 * 3600))
        self.assertEqual([x[3] / 3600 for x in p["schedule"]], [8, 20, 32, 40])
        self.assertEqual([x[1:3] for x in p["schedule"]], [("light", "crash"), ("distance", "crash"),
                                                           ("light", "hang"), ("hub", "crash")])

    def test_graded_refusals(self):
        self.refused(args(mode="graded", env=self.env(OC_INPUT="sim"), expected_bytes_per_hour=1e6), "OC_INPUT=live")
        self.refused(args(mode="graded", env=self.env(), expected_bytes_per_hour=1e6, duration_s=60), "fixed")
        self.refused(args(mode="graded", env=self.env(), expected_bytes_per_hour=1e6, schedule="hub:crash:1"), "fixed")
        self.refused(args(mode="graded", env=self.env()), "expected-bytes-per-hour")
        self.refused(args(mode="graded", env=self.env(), expected_bytes_per_hour=1e6, expected_rate_basis=None),
                     "expected-rate-basis")
        ocsoak.plan(args(mode="graded", env=self.env(), expected_bytes_per_hour=8e6, expected_rate_basis="upper-bound"))
        self.refused(args(mode="graded", env=self.env(OC_UI=None), expected_bytes_per_hour=1e6), "headless")
        ocsoak.plan(args(mode="graded", env=self.env(OC_UI=None), expected_bytes_per_hour=1e6, headless_approved=True))
        # Stage 2C: the CLI is not the physical UI; physical needs both devices.
        self.refused(args(mode="graded", env=self.env(OC_UI="cli3"), expected_bytes_per_hour=1e6), "physical UI")
        self.refused(args(mode="graded", env=self.env(OC_UI_FB=None), expected_bytes_per_hour=1e6), "OC_UI_FB")
        self.refused(args(mode="graded", env=self.env(OC_UI_GPIO=None), expected_bytes_per_hour=1e6), "OC_UI_GPIO")

    def test_configuration_refusals(self):
        self.refused(args(env=self.env(OC_LIFETIME_MS="1000")), "OC_LIFETIME_MS")
        self.refused(args(env=self.env(OC_CHILD_STAT_MS="0")), "OC_CHILD_STAT_MS")
        self.refused(args(env=self.env(OC_HB_LOG_MS="3600001")), "hourly")
        self.refused(args(env=self.env(OC_STORE_DIR="rel/store")), "absolute")
        self.refused(args(env=self.env(), duration_s=100, schedule="light:crash:100"), "before the planned stop")

    def test_rehearsal_defaults(self):
        p = ocsoak.plan(args(env=self.env(OC_INPUT="sim", OC_UI=None)))
        self.assertEqual((p["planned"], len(p["schedule"]), p["graded"]), (3600, 4, False))


class Locks(unittest.TestCase):
    """Concurrent launch prevention with the real launcher (a stub stands in for openchair)."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        d = self.tmp.name
        self.stub = os.path.join(d, "stub")
        with open(self.stub, "w") as f:
            f.write("#!/bin/sh\nexec sleep 30\n")
        os.chmod(self.stub, 0o755)
        self.lock = os.path.join(d, "instance.lock")
        self.envf = os.path.join(d, "env")
        with open(self.envf, "w") as f:
            f.write(f"OC_EXE={self.stub}\nOC_INPUT=sim\nOC_RUNTIME_DIR={d}/rt\nOC_LOG_DIR={d}/log\n"
                    f"OC_STORE_DIR={d}/store\nOC_LOCK={self.lock}\n")
        self.procs = []

    def tearDown(self):
        for p in self.procs:
            if p.poll() is None:
                p.kill()
                p.wait()
            p.stderr.close()
        self.tmp.cleanup()

    def launch(self, env=None):
        p = subprocess.Popen([ocsoak.LAUNCHER, env or self.envf], stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
        self.procs.append(p)
        return p

    def wait_exec(self, p):
        for _ in range(200):
            try:
                if os.readlink(f"/proc/{p.pid}/exe").endswith("sleep"):
                    return
            except OSError:
                pass
            time.sleep(0.01)
        self.fail("launcher did not exec")

    def test_second_launch_refused_while_first_runs(self):
        first = self.launch()
        self.wait_exec(first)
        # Stage 2C: an fd may close between listdir and readlink (sleep's setlocale briefly
        # opens the locale archive on fd 3); skip vanished entries, the lock (fd 9) must remain.
        fds = []
        for n in os.listdir(f"/proc/{first.pid}/fd"):
            try:
                fds.append(os.readlink(f"/proc/{first.pid}/fd/{n}"))
            except FileNotFoundError:
                pass
        self.assertIn(self.lock, fds)                              # held by the exec'd process itself
        second = self.launch()
        self.assertEqual(second.wait(timeout=10), ocsoak.LOCKED_EXIT)
        self.assertIn(b"holds", second.stderr.read())
        first.send_signal(signal.SIGKILL)
        first.wait()
        third = self.launch()
        self.wait_exec(third)                                      # released with the process

    def test_launcher_refuses_lifetime_and_relative_paths(self):
        with open(self.envf, "a") as f:
            f.write("OC_LIFETIME_MS=1000\n")
        self.assertEqual(self.launch().wait(timeout=10), 2)
        self.assertEqual(self.launch("relative/env").wait(timeout=10), 2)

    def test_launcher_pitft_arguments(self):
        """Stage 2C: OC_UI=pitft|pitft3 forwards --ui-fb/--ui-gpio (never --ui-in/--ui-out) and
        refuses a missing or relative device; the CLI path is unchanged."""
        argf = os.path.join(self.tmp.name, "args")
        rec = os.path.join(self.tmp.name, "rec")
        with open(rec, "w") as f:
            f.write(f'#!/bin/sh\nprintf "%s\\n" "$@" > {argf}\n')
        os.chmod(rec, 0o755)
        base = open(self.envf).read().replace(f"OC_EXE={self.stub}", f"OC_EXE={rec}")
        gpio = "/dev/gpiochip0:UP=1,DOWN=2,ENTER=3:active-low:pull-up"

        def run(extra):
            with open(self.envf, "w") as f:
                f.write(base + extra)
            return self.launch().wait(timeout=10)

        self.assertEqual(run(f"OC_UI=pitft3\nOC_UI_FB=/dev/fb1\nOC_UI_GPIO={gpio}\n"), 0)
        args = open(argf).read().split("\n")
        i = args.index("--ui")
        self.assertEqual(args[i:i + 6], ["--ui", "pitft3", "--ui-fb", "/dev/fb1", "--ui-gpio", gpio])
        self.assertNotIn("--ui-in", args)
        self.assertEqual(run(f"OC_UI=pitft3\nOC_UI_GPIO={gpio}\n"), 2)
        self.assertEqual(run(f"OC_UI=pitft\nOC_UI_FB=fb1\nOC_UI_GPIO={gpio}\n"), 2)
        self.assertEqual(run("OC_UI=pitft3\nOC_UI_FB=/dev/fb1\n"), 2)
        self.assertEqual(run("OC_UI=cli3\nOC_UI_IN=/x/k\nOC_UI_OUT=/x/s\n"), 0)
        args = open(argf).read().split("\n")
        self.assertIn("--ui-in", args)
        self.assertNotIn("--ui-fb", args)

    def test_one_runner_per_run(self):
        p = os.path.join(self.tmp.name, "runner.lock")
        fd = ocsoak.take_lock(p)
        self.assertIsNotNone(fd)
        self.assertIsNone(ocsoak.take_lock(p))
        out = subprocess.run([sys.executable, "-c", f"import fcntl,os;fd=os.open({p!r},os.O_WRONLY);"
                              "fcntl.flock(fd,fcntl.LOCK_EX|fcntl.LOCK_NB)"], capture_output=True)
        self.assertNotEqual(out.returncode, 0)                    # also from another process
        os.close(fd)
        self.assertIsNotNone(ocsoak.take_lock(p))


class Sums(unittest.TestCase):
    def test_sums_cover_raw_and_are_written_once(self):
        with tempfile.TemporaryDirectory() as d:
            for sub in ("meta", "raw", "app-log"):
                os.makedirs(os.path.join(d, sub))
                with open(os.path.join(d, sub, "f"), "w") as f:
                    f.write(sub)
            ocsoak.write_sums(d)
            with open(os.path.join(d, "SHA256SUMS")) as f:
                self.assertEqual(sorted(x.split("  ")[1].strip() for x in f), ["app-log/f", "meta/f", "raw/f"])
            with self.assertRaises(FileExistsError):
                ocsoak.write_sums(d)


if __name__ == "__main__":
    unittest.main()
