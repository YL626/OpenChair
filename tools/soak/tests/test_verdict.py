"""soak_verdict on synthetic run directories: boundaries, missing evidence, false passes."""
import json
import os
import tempfile
import unittest

import soak_verdict
from .synth import H, Synth, mono


def status(res, cid):
    return next(r["status"] for r in res["checks"] if r["id"] == cid)


class VerdictBase(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()

    def tearDown(self):
        self.tmp.cleanup()

    def run_synth(self, s: Synth, sums=True, name="run"):
        run = s.write(os.path.join(self.tmp.name, name), sums=sums)
        return soak_verdict.evaluate(run)


class Baseline(VerdictBase):
    def test_complete_graded_run_passes(self):
        res = self.run_synth(Synth())
        bad = [(r["id"], r["status"], r["detail"]) for r in res["checks"] if r["status"] not in ("PASS",)]
        self.assertEqual(res["verdict"], "PASS", bad)
        self.assertEqual((res["course_requirements"], res["project_acceptance"]), ("PASS", "PASS"))
        self.assertTrue(res["graded"])

    def test_main_writes_derived_only(self):
        run = Synth().write(os.path.join(self.tmp.name, "run"))
        before = sorted(os.listdir(os.path.join(run, "raw")))
        rc = soak_verdict.main([run])
        self.assertEqual(rc, 0)
        with open(os.path.join(run, "derived", "VERDICT")) as f:
            self.assertEqual(f.read(), "PASS\n")
        self.assertEqual(sorted(os.listdir(os.path.join(run, "raw"))), before)
        self.assertEqual(soak_verdict.verify_sums(run)[0], "PASS")      # raw untouched by the verdict


class Duration(VerdictBase):
    def test_exactly_48_hours_passes(self):
        res = self.run_synth(Synth(duration_s=48 * H))
        self.assertEqual(status(res, "continuous_duration"), "PASS")

    def test_one_second_short_fails(self):
        res = self.run_synth(Synth(duration_s=48 * H - 1))
        self.assertEqual(status(res, "continuous_duration"), "FAIL")
        self.assertEqual(res["verdict"], "FAIL")

    def test_runner_clock_disagreeing_with_log_needs_review(self):
        s = Synth()
        stop = next(r for r in s.runner if r["type"] == "STOP")
        stop["mono_ns"] -= 30 * 10**9                     # the runner's stop 30 s before the log's
        self.assertEqual(status(self.run_synth(s), "continuous_duration"), "REVIEW")


class Heartbeats(VerdictBase):
    """Coverage at the start, between observations and at the end (limit: 3600 s)."""

    def hb(self, **kw):
        return Synth(hb_s=600.0, **kw)

    def test_late_first_heartbeat_fails(self):
        s = self.hb()
        s.drop(lambda e: e["ev"] == "HB_SUMMARY" and e["comp"] == "light" and e["t"] < s.start + 3601)
        res = self.run_synth(s)
        self.assertEqual(status(res, "hourly_heartbeats"), "FAIL")

    def test_first_heartbeat_at_exactly_one_hour_passes(self):
        s = self.hb()
        s.drop(lambda e: e["ev"] == "HB_SUMMARY" and e["comp"] == "light" and e["t"] < s.start + 3600)
        self.assertEqual(status(self.run_synth(s), "hourly_heartbeats"), "PASS")

    def test_missing_heartbeats_before_the_end_fail(self):
        s = self.hb()
        s.drop(lambda e: e["ev"] == "HB_SUMMARY" and e["comp"] == "distance" and e["t"] > s.stop - 3601)
        res = self.run_synth(s)
        self.assertEqual(status(res, "hourly_heartbeats"), "FAIL")
        self.assertEqual(res["course_requirements"], "FAIL")

    def test_gap_boundary(self):
        for drop_n, want in ((5, "PASS"), (6, "FAIL")):     # 6 x 600 s = 3600 s gap; 7 x 600 = 4200 s
            s = self.hb()
            t0 = s.start + 10 * 3600
            s.drop(lambda e, t0=t0, n=drop_n: e["ev"] == "HB_SUMMARY" and e["comp"] == "hub"
                   and t0 < e["t"] < t0 + n * 600 + 1)
            self.assertEqual(status(self.run_synth(s, name=f"g{drop_n}"), "hourly_heartbeats"), want, drop_n)

    def test_hub_status_bits_may_drop(self):
        # found by the first smoke run: the hub's c4 is a level (status bits), not a count
        s = self.hb()
        hb = [e for e in s.flog if e["ev"] == "HB_SUMMARY" and e["comp"] == "hub"]
        for k, e in enumerate(hb):
            e["msg"] = e["msg"].replace(" c4=0", f" c4={59 if k % 2 else 42}")
        self.assertEqual(status(self.run_synth(s), "cumulative_counts"), "PASS")
        hb[5]["msg"] = hb[5]["msg"].replace(" c1=", " c1=0 x1=")      # a real count still may not drop
        self.assertEqual(status(self.run_synth(s, name="r2"), "cumulative_counts"), "FAIL")

    def test_counter_regression_fails(self):
        s = self.hb()
        hb = [e for e in s.flog if e["ev"] == "HB_SUMMARY" and e["comp"] == "light"]
        hb[3]["msg"] = hb[3]["msg"].replace(" c0=", " c0=0 x0=")
        self.assertEqual(status(self.run_synth(s), "cumulative_counts"), "FAIL")


class Monitor(VerdictBase):
    def test_short_gap_is_only_a_warning(self):
        s = Synth()
        s.drop_mon(s.start + 5 * H, s.start + 5 * H + 400)       # one round missing: 8 min gap
        res = self.run_synth(s)
        self.assertEqual(status(res, "monitor_coverage"), "PASS")
        self.assertTrue(next(r for r in res["checks"] if r["id"] == "monitor_coverage")["detail"]["gaps_over"])
        self.assertEqual(res["verdict"], "PASS")

    def test_gap_over_an_hour_is_incomplete(self):
        s = Synth()
        s.drop_mon(s.start + 5 * H, s.start + 6.2 * H)
        res = self.run_synth(s)
        self.assertEqual(status(res, "monitor_coverage"), "INCOMPLETE")
        self.assertEqual(res["verdict"], "INCOMPLETE")

    def test_missing_end_is_not_assumed_healthy(self):
        s = Synth()
        s.drop_mon(s.stop - 20 * 60, s.stop + 10)
        res = self.run_synth(s)
        self.assertEqual(status(res, "monitor_coverage"), "INCOMPLETE")
        self.assertEqual(status(res, "resident_memory"), "INCOMPLETE")


class Faults(VerdictBase):
    def test_one_unrecovered_fault_fails_project_not_course(self):
        s = Synth()
        t1 = s.start + 8 * H                                       # f1: light crash
        new = next(e["inst"] for e in s.flog if e["ev"] == "SPAWN" and e["comp"] == "light" and e["t"] > t1)
        self.assertEqual(s.drop(lambda e: e["ev"] == "SENSOR_VALID" and e["inst"] == new), 1)
        res = self.run_synth(s)
        self.assertEqual(res["course_requirements"], "PASS")       # other faults recovered
        self.assertEqual(status(res, "all_planned_faults"), "FAIL")
        self.assertEqual(res["verdict"], "FAIL")

    def test_no_recovered_fault_fails_course(self):
        s = Synth()
        s.drop(lambda e: e["ev"] == "SENSOR_VALID" and e["t"] > s.start)
        res = self.run_synth(s)
        self.assertEqual(status(res, "injected_fault_recovered"), "FAIL")

    def test_degradation_must_be_visible(self):
        s = Synth()
        s.drop(lambda e: e["ev"] == "DEGRADED")
        res = self.run_synth(s)
        self.assertEqual(status(res, "injected_fault_recovered"), "FAIL")

    def test_attempt_without_outcome_is_incomplete(self):
        s = Synth()
        s.inj = [r for r in s.inj if not (r["type"] == "injection" and r["id"] == "f4")]
        s.drop(lambda e: e["comp"] == "hub" and e["t"] > s.start + 39 * H and e["ev"] != "HB_SUMMARY")
        res = self.run_synth(s)
        self.assertEqual(status(res, "all_planned_faults"), "INCOMPLETE")

    def test_duplicate_injection_fails(self):
        s = Synth()
        dup = dict(next(r for r in s.inj if r["type"] == "injection" and r["id"] == "f2"))
        dup["mono_ns"] += 10**9
        s.inj.append(dup)
        self.assertEqual(status(self.run_synth(s), "all_planned_faults"), "FAIL")

    def test_skipped_fault_is_explicit_and_fails_project(self):
        s = Synth()
        s.inj = [r for r in s.inj if r["id"] != "f3"]
        s.inj.append({"type": "SKIPPED", "id": "f3", "comp": "light", "kind": "hang", "mono_ns": mono(40 * H),
                      "reason": "system not ready within max postpone"})
        s.drop(lambda e: e["t"] > s.start + 32 * H and e["t"] < s.start + 32 * H + 10 and e["ev"] != "HB_SUMMARY")
        res = self.run_synth(s)
        row = next(r for r in res["checks"] if r["id"] == "all_planned_faults")
        self.assertEqual(row["status"], "FAIL")
        self.assertEqual(next(x for x in row["detail"] if x["id"] == "f3")["outcome"], "SKIPPED")
        self.assertEqual(res["course_requirements"], "PASS")

    def test_unexpected_restart_needs_review(self):
        s = Synth()
        s.spawn(s.start + 3 * H, "distance")                        # nobody injected this
        res = self.run_synth(s)
        self.assertEqual(status(res, "no_unexplained_restarts"), "REVIEW")
        self.assertNotEqual(res["verdict"], "PASS")


class Evidence(VerdictBase):
    def test_altered_raw_file_fails(self):
        run = Synth().write(os.path.join(self.tmp.name, "run"))
        with open(os.path.join(run, "raw", "supervisor.stdout"), "a") as f:
            f.write("edited\n")
        res = soak_verdict.evaluate(run)
        self.assertEqual(status(res, "evidence_integrity"), "FAIL")

    def test_unfinalized_run_is_incomplete(self):
        res = self.run_synth(Synth(), sums=False)
        self.assertEqual(status(res, "evidence_integrity"), "INCOMPLETE")
        self.assertEqual(res["verdict"], "INCOMPLETE")

    def test_sequence_gap_from_a_missed_rotation_is_incomplete(self):
        s = Synth()
        s.seq_gap_after = 500
        res = self.run_synth(s)
        self.assertEqual(status(res, "continuous_duration"), "INCOMPLETE")

    def test_foreign_run_id_fails(self):
        s = Synth()
        s.runner[2]["run_id"] = "other"
        self.assertEqual(status(self.run_synth(s), "evidence_integrity"), "FAIL")


class Continuity(VerdictBase):
    def test_reboot_fails(self):
        s = Synth()
        s.rr(s.start + 10 * H, "ATTACH", previous_gen=0)
        s.runner[-1]["boot_id"] = "boot-2"
        self.assertEqual(status(self.run_synth(s), "continuous_duration"), "FAIL")

    def test_second_supervisor_session_fails(self):
        s = Synth()
        s.extra_sess_at = s.start + 20 * H
        self.assertEqual(status(self.run_synth(s), "continuous_duration"), "FAIL")

    def test_resumed_run_without_exit_status_is_incomplete(self):
        s = Synth()
        s.rr(s.start + 10 * H, "ATTACH", previous_gen=0)
        ex = next(r for r in s.runner if r["type"] == "SUPERVISOR_EXIT")
        ex.update(source="unavailable", returncode=None)
        res = self.run_synth(s)
        self.assertEqual(status(res, "orderly_end"), "INCOMPLETE")
        self.assertEqual(res["verdict"], "INCOMPLETE")

    def test_unexpected_supervisor_exit_fails(self):
        s = Synth()
        s.runner = [r for r in s.runner if r["type"] != "STOP"]
        s.drop(lambda e: e["ev"] in ("SUPERVISOR_STOPPING", "SUPERVISOR_STOP", "LOG_CLOSE", "SUPERVISOR_COUNTERS"))
        res = self.run_synth(s)
        self.assertEqual(status(res, "continuous_duration"), "FAIL")

    def test_forced_shutdown_fails(self):
        s = Synth()
        s.ev(s.stop + 0.55, "SHUTDOWN_FORCED", pid=500)
        self.assertEqual(status(self.run_synth(s), "orderly_end"), "FAIL")

    def test_nonzero_exit_status_fails(self):
        s = Synth()
        next(r for r in s.runner if r["type"] == "SUPERVISOR_EXIT")["returncode"] = 1
        self.assertEqual(status(self.run_synth(s), "orderly_end"), "FAIL")


class Identity(VerdictBase):
    def test_build_problems_fail_graded_run(self):
        s = Synth()
        s.meta["build_problems"] = ["binary does not match BUILDINFO"]
        self.assertEqual(status(self.run_synth(s), "graded_configuration"), "FAIL")

    def test_binary_changed_during_run_fails(self):
        s = Synth()
        next(r for r in s.runner if r["type"] == "FINALIZED")["binary_sha256_end"] = "def"
        self.assertEqual(status(self.run_synth(s), "graded_configuration"), "FAIL")

    def test_simulated_startup_in_graded_run_fails(self):
        s = Synth()
        next(e for e in s.flog if e["ev"] == "STARTUP_COMPLETE")["origin"] = "SIMULATED"
        self.assertEqual(status(self.run_synth(s), "graded_configuration"), "FAIL")

    def test_headless_graded_run_needs_approval(self):
        s = Synth()
        s.meta["ui"] = None
        self.assertEqual(status(self.run_synth(s), "graded_configuration"), "FAIL")
        s.meta["headless_approved"] = True
        self.assertEqual(status(self.run_synth(s, name="r2"), "graded_configuration"), "PASS")


class Rehearsal(VerdictBase):
    def test_rehearsal_never_qualifies_as_graded_pass(self):
        res = self.run_synth(Synth(graded=False, input_mode="sim"))
        self.assertEqual(res["verdict"], "REHEARSAL-PASS")
        self.assertFalse(res["graded"])
        self.assertIn("never graded", res["evidence_class"])

    def test_graded_flag_with_simulated_input_is_not_graded(self):
        s = Synth(graded=True, input_mode="sim")
        res = self.run_synth(s)
        self.assertTrue(res["verdict"].startswith("REHEARSAL-"))
        self.assertFalse(res["graded"])

    def test_live_rehearsal_is_still_a_rehearsal(self):
        res = self.run_synth(Synth(graded=False, input_mode="live"))
        self.assertTrue(res["verdict"].startswith("REHEARSAL-"))

    def test_missing_meta_is_incomplete(self):
        run = os.path.join(self.tmp.name, "empty")
        os.makedirs(run)
        res = soak_verdict.evaluate(run)
        self.assertEqual(res["verdict"], "REHEARSAL-INCOMPLETE")


if __name__ == "__main__":
    unittest.main()
