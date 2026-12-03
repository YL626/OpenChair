"""S10.4 fresh-context review corrections (IMPLEMENTATION_NOTES section 30): fail-first tests.

1  the runner loop survives an exception in one tick (records RUNNER_ERROR) and still stops
2  a planned STOP whose SIGTERM was not delivered is retried, not treated as sent; a resumed
   runner re-sends it; plan() refuses a host without pidfd
3  a leftover `.tmp-` link from an interrupted collection is kept as evidence, not unlinked
4  a graded build check refuses a checkout with modified tracked files
7  an operator stop is visible in the verdict (REVIEW)
"""
import json
import os
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from unittest import mock

import ocsoak
from .synth import H, Synth
from .test_runner import args
from .test_verdict import VerdictBase, status


def make_run(tmp, planned_s=0.5):
    run = os.path.join(tmp, "run")
    for d in ("meta", "raw/flog", "app-log", "store"):
        os.makedirs(os.path.join(run, d))
    meta = {"run_id": "t", "settle_s": 1.0, "monitor_interval_s": 0.5, "planned_duration_s": planned_s,
            "store_dir": os.path.join(run, "store"), "reserve_bytes": 1, "expected_bytes_per_hour": 1.0,
            "origin": "SIMULATED", "max_postpone_s": 1.0, "schedule": [], "exe": "/nonexistent"}
    return run, meta


class Victim:
    """A real child process standing in for the supervisor (killed by SIGTERM)."""

    def __init__(self):
        self.proc = subprocess.Popen([sys.executable, "-c", "import time; time.sleep(120)"])
        for _ in range(100):
            ident = ocsoak.proc_identity(self.proc.pid)
            if ident:
                break
            time.sleep(0.02)
        self.starttime = ident[0]

    def attach(self, r):
        r.proc, r.pid, r.starttime = self.proc, self.proc.pid, self.starttime
        r.startup_mono = ocsoak.mono_ns()

    def close(self):
        if self.proc.poll() is None:
            self.proc.kill()
        self.proc.wait()


def run_loop(r, timeout):
    err = []

    def body():
        try:
            r.loop([])
        except Exception as e:                       # noqa: BLE001 - reported to the test
            err.append(e)

    t = threading.Thread(target=body, daemon=True)
    t.start()
    t.join(timeout)
    return t.is_alive(), err


def records(run, name="runner.jsonl"):
    with open(os.path.join(run, "raw", name)) as f:
        return [json.loads(x) for x in f if x.strip()]


class LoopResilience(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.v = Victim()

    def tearDown(self):
        self.v.close()
        self.tmp.cleanup()

    def test_exception_in_a_tick_is_recorded_and_the_run_still_stops(self):
        run, meta = make_run(self.tmp.name)
        r = ocsoak.Runner(run, meta)
        self.addCleanup(lambda: [log.close() for log in (r.ev, r.inj, r.mon)])
        self.v.attach(r)
        real = r.collector.collect
        calls = {"n": 0}

        def flaky():
            calls["n"] += 1
            if calls["n"] == 1:
                raise OSError(28, "No space left on device")
            return real()

        r.collector.collect = flaky
        hung, err = run_loop(r, 20)
        self.assertFalse(hung, "loop did not finish")
        self.assertEqual(err, [])
        recs = records(run)
        self.assertTrue(any(x["type"] == "RUNNER_ERROR" and x.get("errno") == 28 for x in recs), recs)
        self.assertTrue(any(x["type"] == "STOP" for x in recs))
        self.assertIsNotNone(self.v.proc.poll())

    def test_undelivered_stop_is_retried_not_marked_sent(self):
        run, meta = make_run(self.tmp.name)
        r = ocsoak.Runner(run, meta)
        self.addCleanup(lambda: [log.close() for log in (r.ev, r.inj, r.mon)])
        self.v.attach(r)
        real = ocsoak.signal_verified
        calls = {"n": 0}

        def flaky(pid, st, sig):
            calls["n"] += 1
            return "pidfd_open: 24" if calls["n"] == 1 else real(pid, st, sig)

        with mock.patch.object(ocsoak, "signal_verified", flaky), \
                mock.patch.object(ocsoak, "STOP_RETRY_S", 0.5, create=True):
            hung, err = run_loop(r, 20)
        self.assertFalse(hung, "loop did not finish")
        self.assertEqual(err, [])
        recs = records(run)
        sent = [x for x in recs if x["type"] == "SIGNAL_SENT"]
        self.assertEqual([x["result"] for x in sent][:2], ["pidfd_open: 24", "ok"])
        self.assertTrue(all(x["why"] == "PLANNED" for x in sent[:2]), sent)
        self.assertEqual(sum(x["type"] == "STOP" for x in recs), 1)
        self.assertFalse(any(x["type"] == "STOP_TIMEOUT" for x in recs))

    def test_stop_sent_requires_a_delivered_signal(self):
        recs = [{"type": "STOP", "reason": "PLANNED"},
                {"type": "SIGNAL_SENT", "signal": "SIGTERM", "why": "PLANNED", "result": "pidfd_open: 24"}]
        self.assertFalse(ocsoak.stop_delivered(recs))
        recs.append({"type": "SIGNAL_SENT", "signal": "SIGTERM", "why": "PLANNED", "result": "ok"})
        self.assertTrue(ocsoak.stop_delivered(recs))


class DiskRecordCadence(unittest.TestCase):
    """Found by the one-hour rehearsal (section 30, R11): a DISK record was written only
    when the decision changed or a disk check fell in the same 0.2 s tick as the runner
    heartbeat, so an hour with a steady decision left only the start record."""

    def test_record_on_change_and_at_least_every_heartbeat_interval(self):
        due = ocsoak.disk_record_due
        self.assertTrue(due("ok", None, 0.0, None))                     # first check
        self.assertFalse(due("ok", "ok", 60.0, 0.0))
        self.assertTrue(due("warn_rate", "ok", 61.0, 0.0))              # decision changed
        self.assertTrue(due("ok", "ok", ocsoak.RUNNER_HB_S, 0.0))       # periodic, independent of ticks
        self.assertFalse(due("ok", "ok", ocsoak.RUNNER_HB_S - 1, 0.0))


class PidfdPreflight(unittest.TestCase):
    def test_plan_refuses_without_pidfd(self):
        with tempfile.TemporaryDirectory() as tmp:
            env = os.path.join(tmp, "env")
            with open(env, "w") as f:
                f.write("OC_EXE=/x/openchair\nOC_INPUT=sim\nOC_RUNTIME_DIR=/x/run\nOC_LOG_DIR=/x/log\n"
                        "OC_STORE_DIR=/x/store\nOC_LOCK=/x/lock\n")
            ocsoak.plan(args(env=env))
            with mock.patch.object(ocsoak.ocinject.PidfdOps, "available", lambda self: False):
                with self.assertRaises(ValueError) as cm:
                    ocsoak.plan(args(env=env))
            self.assertIn("pidfd", str(cm.exception))


class CollectorLeftover(unittest.TestCase):
    def test_leftover_tmp_link_is_kept_as_evidence(self):
        with tempfile.TemporaryDirectory() as tmp:
            logdir, dest = os.path.join(tmp, "app-log"), os.path.join(tmp, "flog")
            os.makedirs(logdir)
            os.makedirs(dest)
            src = os.path.join(logdir, "fallback.log")
            with open(src, "w") as f:
                f.write("old inode\n")
            os.link(src, os.path.join(dest, ".tmp-fallback.log"))    # runner died before the rename
            ino = os.stat(src).st_ino
            os.unlink(src)                                           # rotation discarded the name
            with open(src, "w") as f:
                f.write("new inode\n")
            c = ocsoak.FlogCollector(logdir, dest, None)
            c.collect()
            kept = {os.lstat(os.path.join(dest, n)).st_ino for n in os.listdir(dest) if not n.startswith(".tmp-")}
            self.assertIn(ino, kept)
            self.assertIn(os.stat(src).st_ino, kept)
            self.assertFalse(any(n.startswith(".tmp-") for n in os.listdir(dest)))


class CheckoutModified(unittest.TestCase):
    def test_modified_tracked_file_is_a_build_problem(self):
        with tempfile.TemporaryDirectory() as repo:
            g = ["git", "-C", repo, "-c", "user.name=t", "-c", "user.email=t@example.invalid"]
            subprocess.run(["git", "init", "-q", repo], check=True)
            with open(os.path.join(repo, "a.sh"), "w") as f:
                f.write("one\n")
            subprocess.run(g + ["add", "a.sh"], check=True)
            subprocess.run(g + ["commit", "-qm", "c"], check=True)
            head = subprocess.run(["git", "-C", repo, "rev-parse", "HEAD"], capture_output=True, text=True,
                                  check=True).stdout.strip()
            exe = os.path.join(repo, "bin")
            with open(exe, "wb") as f:
                f.write(b"x")
            info = {"format": "openchair-buildinfo-1", "commit": head, "dirty": "0",
                    "binary_sha256": ocsoak.sha256_file(exe)}
            self.assertEqual(ocsoak.build_problems(exe, info, repo), [])
            with open(os.path.join(repo, "a.sh"), "a") as f:
                f.write("two\n")
            self.assertTrue(any("modified" in p for p in ocsoak.build_problems(exe, info, repo)))


class OperatorStop(VerdictBase):
    def test_operator_stop_is_visible(self):
        s = Synth()
        s.rr(48.4 * H, "OPERATOR_STOP")
        res = self.run_synth(s)
        self.assertEqual(status(res, "runner_continuity_and_disk"), "REVIEW")
        self.assertEqual(res["verdict"], "REVIEW")


if __name__ == "__main__":
    unittest.main()
