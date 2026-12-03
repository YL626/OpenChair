"""Process-level tests of the S10.6 harness binary named by OC_ACCURACY_BIN
(plain or ASan build; OC_ACCURACY_VALGRIND=1 runs it under Valgrind memcheck).
SIMULATED input only."""
import json
import os
import subprocess
import tempfile
import unittest

import accuracy as A

BIN = os.environ.get("OC_ACCURACY_BIN", "")
VALGRIND = os.environ.get("OC_ACCURACY_VALGRIND") == "1"


def run(*args, timeout=300):
    cmd = [BIN, *args]
    if VALGRIND:
        cmd = ["valgrind", "-q", "--error-exitcode=99", "--leak-check=full",
               "--errors-for-leak-kinds=definite,possible", *cmd]
    return subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)


@unittest.skipUnless(BIN, "OC_ACCURACY_BIN not set")
class Harness(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)

    def scen(self, text):
        p = os.path.join(self.tmp.name, "s.txt")
        with open(p, "w") as f:
            f.write(text)
        return p

    def lines(self, p, tag):
        return [A.kv(ln) for ln in p.stdout.splitlines() if ln.startswith(tag + " ")]

    def test_fixture_matches_the_generator_spec(self):
        p = run("--list-codes")
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertEqual(A.check_codes(p.stdout), [])

    def test_known_unknown_and_rejected_trials(self):
        p = run("--scenarios", self.scen("id=1 seed=1 groups=4,1,2 phase=2500\n"
                                         "id=2 seed=2 groups=2,1,3\n"
                                         "id=3 seed=3 groups=2,3 dmove_at=6000 dmove_mm=20\n"))
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertEqual(p.stderr, "")
        hdr = self.lines(p, "HARNESS")
        self.assertEqual((len(hdr), hdr[0]["input"], hdr[0]["calibration_validated"]), (1, "SIMULATED", "0"))
        r = {int(d["id"]): d for d in self.lines(p, "RES")}
        self.assertEqual((r[1]["outcome"], r[1]["pattern"], r[1]["code_id"], r[1]["diagnosis"]),
                         ("TEST_MATCH", "4,1,2", "F-4-1-2", "0"))
        self.assertEqual((r[2]["outcome"], r[2]["pattern"], r[2]["code_id"]), ("UNKNOWN_PATTERN", "2,1,3", "-"))
        self.assertEqual((r[3]["outcome"], r[3]["pattern"], r[3]["fusion_reason"]), ("RETRY", "-", "POSITION"))
        for d in r.values():
            self.assertEqual(d["origin"], "2")                      # OC_ORIGIN_SIMULATED

    def test_refused_lines_are_reported_and_do_not_stop_the_run(self):
        bad = ["id=1 groups=2,3 zzz=1", "id=2 groups=2,3 on=1 on=2", "id=3 groups=2,3 on=0",
               "groups=2,3", "id=5", "id=6 groups=2,,3", "id=7 groups=2,3 alt_cycle=1",
               "id=8 groups=2,3 tjit=150", "id=9 groups=17", "noequals", "id=11 groups=2,3 " + "x" * 1100]
        p = run("--scenarios", self.scen("\n".join(bad) + "\n# comment\n\nid=12 seed=1 groups=3\n"))
        self.assertEqual(p.returncode, 1, p.stderr)
        errs = self.lines(p, "ERR")
        self.assertEqual([int(e["line"]) for e in errs], list(range(1, 12)))
        r = self.lines(p, "RES")
        self.assertEqual([(d["id"], d["outcome"]) for d in r], [("12", "TEST_MATCH")])

    def test_schedule_export_is_the_rendered_led_schedule(self):
        p = run("--schedules", self.scen("id=1 seed=4 groups=2,3 cycles=2 tjit=20\n"
                                         "id=2 seed=4 groups=1 cycles=1 phase=5000\n"))
        self.assertEqual(p.returncode, 0, p.stderr)
        self.assertNotIn("HARNESS", p.stdout)
        sch = {int(d["id"]): d for d in self.lines(p, "SCHED")}
        iv = [tuple(int(x) for x in pair.split("-")) for pair in sch[1]["us"].split(",")]
        self.assertEqual(len(iv), 10)                                # 5 flashes x 2 cycles
        self.assertEqual(iv[0][0], 1000000)                          # lead 1000 ms, phase 0
        for a, b in iv:
            self.assertTrue(180000 <= b - a <= 220000, (a, b))       # on 200 +/- 20 ms
        self.assertTrue(all(iv[i][1] < iv[i + 1][0] for i in range(len(iv) - 1)))
        self.assertEqual((sch[2]["n"], sch[2]["us"]), ("0", "-"))    # phase beyond the only flash

    def test_usage_and_io_errors(self):
        self.assertEqual(run().returncode, 2)
        self.assertEqual(run("--scenarios").returncode, 2)
        self.assertEqual(run("--scenarios", os.path.join(self.tmp.name, "absent")).returncode, 2)

    def test_deterministic_output(self):
        s = self.scen("id=1 seed=9 groups=2,3 noise=150\nid=2 seed=9 groups=1,4 dnoise=10\n")
        self.assertEqual(run("--scenarios", s).stdout, run("--scenarios", s).stdout)

    @unittest.skipIf(VALGRIND, "the full set is run once by the plain/ASan targets")
    def test_end_to_end_run_keeps_ground_truth_away_from_the_harness(self):
        out = os.path.join(self.tmp.name, "run")
        rc, problems, s, _ = A.run(os.path.abspath(BIN), 370, out)
        self.assertEqual((rc, problems, s["integrity_problems"]), (0, [], []))
        with open(os.path.join(out, "run.json")) as f:
            meta = json.load(f)
        self.assertEqual(meta["argv"][1:], ["--scenarios", os.path.join(out, "scenarios.txt")])
        # seeded regression baseline of the current pipeline: no unsafe output, every determinate
        # trial as specified (a legitimate pipeline change must re-justify any difference)
        self.assertEqual(s["metrics"]["unsafe_outputs_all_trials"]["num"], 0, s["nonconforming"])
        self.assertEqual(s["nonconforming"], [])
        self.assertEqual(s["reason_disagreements"], [])
        self.assertEqual(s["metrics"]["trials"] + s["band_edge"]["trials"],
                         s["metrics"]["trials_total_including_band_edge"])
        with open(os.path.join(out, "SHA256SUMS")) as f:
            names = {ln.split()[1] for ln in f}
        self.assertTrue({"scenarios.txt", "expected.jsonl", "raw_results.txt", "summary.json"} <= names)


if __name__ == "__main__":
    unittest.main()
