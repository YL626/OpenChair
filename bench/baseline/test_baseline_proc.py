"""Process-level tests of the S10.5 threaded baseline (experiment tooling).

Runs the oc_baseline binary named by OC_BASELINE_BIN (plain, ASan or TSan
build; OC_BASELINE_VALGRIND=1 runs it under Valgrind memcheck) and checks:
thread lifecycle and cleanup (clean stop, every thread joined, abandoned
thread joined at shutdown), contained thread exit and hang recovery through
the supervisor's oc_recovery policy, the unaffected source continuing,
in-order delivery and exact sample accounting at a clean stop, the
process-fatal fault, and argument refusal. OC_BASELINE_SCALE stretches the
timing tolerances for instrumented builds.
"""
import os
import re
import signal
import subprocess
import unittest

BIN = os.environ.get("OC_BASELINE_BIN", "")
SCALE = float(os.environ.get("OC_BASELINE_SCALE", "1"))
VALGRIND = os.environ.get("OC_BASELINE_VALGRIND") == "1"


def kv(line):
    return dict(re.findall(r"(\w+)=(\S+)", line))


def run(*args, timeout=60):
    cmd = [BIN, *args]
    if VALGRIND:
        cmd = ["valgrind", "-q", "--error-exitcode=99", "--leak-check=full",
               "--errors-for-leak-kinds=definite,possible", *cmd]
    p = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout * SCALE)
    lines = p.stdout.splitlines()
    return p, lines


def tagged(lines, tag, **match):
    out = []
    for ln in lines:
        if ln.startswith(tag + " "):
            d = kv(ln)
            if all(d.get(k) == str(v) for k, v in match.items()):
                out.append(d)
    return out


@unittest.skipUnless(BIN, "OC_BASELINE_BIN not set")
class Baseline(unittest.TestCase):
    def ms(self, n):
        return str(int(n * SCALE))

    def assert_clean(self, p, lines, joined):
        self.assertEqual(p.returncode, 0, p.stderr[-2000:])
        self.assertEqual(p.stderr.strip(), "", "sanitizer/valgrind output")
        stop = tagged(lines, "BEV", ev="STOP")
        self.assertEqual(len(stop), 1)
        self.assertEqual((stop[0]["clean"], stop[0]["join_timeouts"], stop[0]["joined"]), ("1", "0", str(joined)))

    def final_src(self, lines, src):
        rows = tagged(lines, "SRC", src=src)
        return rows[-1]

    def test_steady_state_exact_accounting_and_order(self):
        p, lines = run("--duration-ms", self.ms(3000))
        self.assert_clean(p, lines, joined=2)
        self.assertEqual(len(tagged(lines, "READY")), 1)
        for src in ("light", "distance"):
            summ = tagged(lines, "SUMMARY", role=src)
            self.assertEqual(len(summ), 1)
            s = self.final_src(lines, src)
            # clean stop: workers joined before the queue closed, the hub drained it
            self.assertEqual(int(s["accepted"]), int(summ[0]["sent"]))
            self.assertEqual((s["lost"], s["dup"], s["regr"], s["ts_back"], s["check_fail"]), ("0",) * 5)
            self.assertEqual(int(summ[0]["sent"]) + int(summ[0]["bp_drop"]), int(summ[0]["attempted"]))
        # 20 ms / 50 ms periods
        light = int(tagged(lines, "SUMMARY", role="light")[0]["attempted"])
        dist = int(tagged(lines, "SUMMARY", role="distance")[0]["attempted"])
        if SCALE == 1:
            self.assertTrue(140 <= light <= 151 and 55 <= dist <= 61, (light, dist))
        self.assertTrue(tagged(lines, "SAMPLAT", src="light") and tagged(lines, "SAMPLATB", src="light"))

    def test_contained_thread_exit_is_restarted_without_touching_the_other_source(self):
        p, lines = run("--duration-ms", self.ms(5000), "--fault", "light:exit:" + self.ms(1000))
        self.assert_clean(p, lines, joined=2)
        det = tagged(lines, "BEV", ev="DETECT", src="light")
        self.assertEqual([d["reason"] for d in det], ["CRASH"])
        fault = tagged(lines, "BEV", ev="FAULT", src="light")[0]
        self.assertLess(int(det[0]["t_ns"]) - int(fault["t_ns"]), 200e6 * SCALE)   # woken, not polled late
        spawns = tagged(lines, "BEV", ev="SPAWN", src="light")
        self.assertEqual(len(spawns), 2)
        backoff = int(spawns[1]["t_ns"]) - int(det[0]["t_ns"])
        self.assertTrue(990e6 <= backoff <= 1000e6 + 200e6 * SCALE, backoff)        # the 1 s policy backoff
        new = spawns[1]["inst"]
        self.assertTrue(tagged(lines, "BEV", ev="SOURCE_VALID", src="light", inst=new))
        # distance: one instance throughout, nothing lost
        self.assertEqual(len(tagged(lines, "BEV", ev="SPAWN", src="distance")), 1)
        d = self.final_src(lines, "distance")
        self.assertEqual((d["gen"], d["lost"]), ("1", "0"))

    def test_hang_detected_abandoned_replaced_and_joined_at_stop(self):
        p, lines = run("--duration-ms", self.ms(8000), "--fault", "distance:hang:" + self.ms(1500))
        self.assert_clean(p, lines, joined=3)
        fault = tagged(lines, "BEV", ev="FAULT", src="distance")[0]
        det = tagged(lines, "BEV", ev="DETECT", src="distance")
        self.assertEqual([d["reason"] for d in det], ["HANG"])
        dt = int(det[0]["t_ns"]) - int(fault["t_ns"])
        self.assertTrue(2.0e9 <= dt <= 3.2e9 + 0.5e9 * SCALE, dt)   # last heartbeat + 3 x 1 s
        self.assertEqual(len(tagged(lines, "BEV", ev="ABANDON", src="distance")), 1)
        self.assertEqual(len(tagged(lines, "BEV", ev="ABANDONED_RETURN", src="distance")), 1)
        self.assertEqual(tagged(lines, "BEV", ev="STOP")[0]["abandoned"], "1")
        self.assertEqual(len(tagged(lines, "BEV", ev="SPAWN", src="light")), 1)
        self.assertEqual(self.final_src(lines, "light")["lost"], "0")
        new = tagged(lines, "BEV", ev="SPAWN", src="distance")[1]["inst"]
        self.assertTrue(tagged(lines, "BEV", ev="SOURCE_VALID", src="distance", inst=new))

    def test_repeated_exits_follow_the_backoff_sequence(self):
        p, lines = run("--duration-ms", self.ms(9000), "--fault", "light:exit:" + self.ms(500),
                       "--fault", "light:exit:" + self.ms(2000), "--fault", "light:exit:" + self.ms(4500))
        self.assert_clean(p, lines, joined=2)
        delays = [r["delay_ms"] for r in tagged(lines, "BEV", ev="REC", src="light", to="BACKOFF", reason="CRASH")]
        self.assertEqual(delays, ["1000", "2000", "4000"])

    def test_process_fatal_fault_ends_the_process(self):
        if VALGRIND:
            self.skipTest("SIGKILL under valgrind reports nothing useful")
        p, lines = run("--duration-ms", self.ms(5000), "--fault", "light:crash:" + self.ms(800))
        self.assertEqual(p.returncode, -signal.SIGKILL)
        self.assertEqual(len(tagged(lines, "BEV", ev="FAULT", kind="crash")), 1)
        self.assertFalse(tagged(lines, "BEV", ev="STOP"))

    def test_sigterm_stops_cleanly(self):
        cmd = [BIN, "--duration-ms", "60000"]
        if VALGRIND:
            cmd = ["valgrind", "-q", "--error-exitcode=99", "--leak-check=full",
                   "--errors-for-leak-kinds=definite,possible", *cmd]
        pr = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        try:
            out, err = pr.communicate(timeout=1.5 * SCALE)
        except subprocess.TimeoutExpired:
            pr.send_signal(signal.SIGTERM)
            out, err = pr.communicate(timeout=30 * SCALE)
        lines = out.splitlines()
        self.assertEqual(pr.returncode, 0, err[-2000:])
        self.assertEqual(tagged(lines, "BEV", ev="STOPPING")[0]["why"], "signal")
        self.assertEqual(tagged(lines, "BEV", ev="STOP")[0]["clean"], "1")

    def test_usage_errors(self):
        for args in ([], ["--duration-ms", "0"], ["--duration-ms", "100", "--stat-ms", "50"],
                     ["--duration-ms", "100", "--fault", "hub:crash:1"],
                     ["--duration-ms", "100", "--fault", "light:sigstop:1"], ["--bogus", "1"]):
            p = subprocess.run([BIN, *args], capture_output=True, text=True, timeout=10)
            self.assertEqual(p.returncode, 2, args)


if __name__ == "__main__":
    unittest.main()
