"""ocmon / ocinject on a fake /proc tree: parsing, process replacement, PID reuse, target choice."""
import io
import json
import os
import signal
import tempfile
import unittest

import ocinject
import ocmon


def mkproc(root, pid, ppid, comm="openchair", state="S", utime=0, stime=0, start=1000, rss=2000, fds=7,
           argv=("openchair",)):
    d = os.path.join(root, str(pid))
    os.makedirs(os.path.join(d, "fd"), exist_ok=True)
    # fields 3.. : state ppid pgrp session tty tpgid flags minflt cminflt majflt cmajflt utime stime
    #              cutime cstime priority nice num_threads itrealvalue starttime ...
    rest = [state, str(ppid)] + ["0"] * 9 + [str(utime), str(stime), "0", "0", "20", "0", "1", "0", str(start),
                                             "0", "0"]
    with open(os.path.join(d, "stat"), "w") as f:
        f.write(f"{pid} ({comm}) " + " ".join(rest) + "\n")
    with open(os.path.join(d, "status"), "w") as f:
        f.write(f"Name:\t{comm}\nVmRSS:\t{rss} kB\n")
    with open(os.path.join(d, "cmdline"), "wb") as f:
        f.write(b"\0".join(a.encode() for a in argv) + b"\0")
    for k in range(fds):
        open(os.path.join(d, "fd", str(k)), "w").close()


class ProcParsing(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.p = self.tmp.name

    def tearDown(self):
        self.tmp.cleanup()

    def test_comm_with_spaces_and_paren(self):
        mkproc(self.p, 10, 1, comm="a) b (c", utime=5, stime=7, start=4242)
        st = ocmon.read_stat(10, self.p)
        self.assertEqual((st["comm"], st["ppid"], st["utime"], st["stime"], st["starttime"]),
                         ("a) b (c", 1, 5, 7, 4242))

    def test_gone_and_role(self):
        self.assertIsNone(ocmon.read_stat(99, self.p))
        mkproc(self.p, 11, 10, argv=("openchair", "--role", "light", "--instance", "4"))
        self.assertEqual(ocmon.read_role(11, self.p), ("light", 4))
        self.assertEqual(ocmon.count_fds(11, self.p), 7)
        self.assertEqual(ocmon.read_rss_kib(11, self.p), 2000)

    def test_sample_root_and_children_only(self):
        mkproc(self.p, 10, 1, argv=("openchair", "--role", "supervisor"))
        mkproc(self.p, 11, 10, argv=("openchair", "--role", "light", "--instance", "1"))
        mkproc(self.p, 12, 10, argv=("openchair", "--role", "hub", "--instance", "3"))
        mkproc(self.p, 13, 11)                                     # grandchild: not sampled
        mkproc(self.p, 20, 1)                                      # unrelated
        recs, vanished = ocmon.sample(10, self.p)
        self.assertEqual(sorted(r["pid"] for r in recs), [10, 11, 12])
        self.assertEqual(vanished, 0)
        self.assertTrue(all(isinstance(r["mono_ns"], int) for r in recs))


def rec(t_s, pid, start, role, inst, ticks, rss=2000, fds=7):
    return {"type": "proc", "mono_ns": int(t_s * 1e9), "pid": pid, "starttime": start, "role": role, "inst": inst,
            "utime": ticks, "stime": 0, "threads": 1, "rss_kib": rss, "fds": fds, "state": "S", "ppid": 1}


class Summaries(unittest.TestCase):
    def test_pid_reuse_is_a_different_process(self):
        rs = [rec(0, 50, 100, "light", 1, 0), rec(10, 50, 100, "light", 1, 100),        # 1 s CPU in 10 s
              rec(12, 50, 900, "light", 4, 5000), rec(22, 50, 900, "light", 4, 5050)]   # same PID, new process
        s = ocmon.summarize(rs, clk_tck=100)
        self.assertEqual(len(s["processes"]), 2)
        a, b = s["processes"]
        self.assertAlmostEqual(a["cpu_pct"], 10.0)
        self.assertAlmostEqual(b["cpu_pct"], 5.0)                  # never 5000 ticks across identities
        self.assertEqual(s["roles"]["light"]["instances"], [1, 4])

    def test_fd_growth_detected(self):
        rs = [rec(0, 1, 1, "supervisor", None, 0, fds=9), rec(5, 1, 1, "supervisor", None, 0, fds=11, rss=2100),
              rec(0, 2, 5, "hub", 3, 0, fds=9), rec(5, 3, 6, "hub", 6, 0, fds=10)]
        s = ocmon.summarize(rs, clk_tck=100, root_pid=1)
        self.assertEqual(s["supervisor"]["fd_growth"], 2)
        self.assertEqual(s["supervisor"]["rss_growth_kib"], 100)
        self.assertFalse(s["roles"]["hub"]["fds_constant_across_processes"])

    def test_steady_window_excludes_startup_and_shutdown(self):
        rs = [rec(0, 1, 1, "supervisor", None, 0, fds=6), rec(1, 1, 1, "supervisor", None, 0, fds=9),
              rec(5, 1, 1, "supervisor", None, 0, fds=9), rec(9, 1, 1, "supervisor", None, 0, fds=4)]
        s = ocmon.summarize(rs, clk_tck=100, root_pid=1, steady=(int(1e9), int(8e9)))
        self.assertEqual((s["supervisor"]["fd_growth"], s["supervisor"]["samples"]), (0, 2))
        self.assertEqual(ocmon.summarize(rs, clk_tck=100, root_pid=1)["supervisor"]["fd_growth"], -2)

    def test_children_compared_by_max_fds(self):
        rs = [rec(0, 2, 5, "light", 1, 0, fds=7), rec(1, 2, 5, "light", 1, 0, fds=5),   # closing at exit
              rec(2, 3, 6, "light", 4, 0, fds=7)]
        self.assertTrue(ocmon.summarize(rs, clk_tck=100)["roles"]["light"]["fds_constant_across_processes"])

    def test_single_sample_has_no_cpu(self):
        s = ocmon.summarize([rec(0, 1, 1, "hub", 3, 10)], clk_tck=100)
        self.assertIsNone(s["processes"][0]["cpu_pct"])


class Injector(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.p = self.tmp.name
        mkproc(self.p, 10, 1, argv=("openchair", "--role", "supervisor"))

    def tearDown(self):
        self.tmp.cleanup()

    def test_records_identity_before_signal(self):
        mkproc(self.p, 11, 10, start=777, argv=("openchair", "--role", "light", "--instance", "4"))
        sent = []
        out = io.StringIO()
        r = ocinject.inject(10, "light", "hang", "inj-1", "SIMULATED", out, self.p,
                            kill=lambda pid, sig: sent.append((pid, sig)))
        self.assertEqual(sent, [(11, signal.SIGSTOP)])
        self.assertTrue(r["ok"])
        self.assertEqual((r["pid"], r["starttime"], r["inst"], r["signal"]), (11, 777, 4, "SIGSTOP"))
        self.assertLessEqual(r["mono_ns"], r["after_mono_ns"])
        self.assertEqual(json.loads(out.getvalue())["id"], "inj-1")

    def test_ambiguous_or_stopped_targets_refused(self):
        mkproc(self.p, 11, 10, argv=("openchair", "--role", "light", "--instance", "1"))
        mkproc(self.p, 12, 10, argv=("openchair", "--role", "light", "--instance", "4"))
        self.assertIsNone(ocinject.find_child(10, "light", self.p))        # two live candidates
        mkproc(self.p, 12, 10, state="Z", argv=("openchair", "--role", "light", "--instance", "4"))
        self.assertEqual(ocinject.find_child(10, "light", self.p)[0], 11)  # zombie ignored
        mkproc(self.p, 11, 10, state="T", argv=("openchair", "--role", "light", "--instance", "1"))
        self.assertIsNone(ocinject.find_child(10, "light", self.p))        # stopped: already hung

    def test_failed_signal_is_failed_injection(self):
        mkproc(self.p, 11, 10, argv=("openchair", "--role", "hub", "--instance", "3"))

        def boom(pid, sig):
            raise ProcessLookupError(3, "gone")
        r = ocinject.inject(10, "hub", "crash", "inj-2", "SIMULATED", io.StringIO(), self.p, kill=boom)
        self.assertFalse(r["ok"])
        r = ocinject.inject(10, "distance", "crash", "inj-3", "SIMULATED", io.StringIO(), self.p)
        self.assertEqual((r["ok"], r["error"]), (False, "no unique running target"))


if __name__ == "__main__":
    unittest.main()
